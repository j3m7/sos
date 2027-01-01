# A trial of shared libraries (FDPIC)

**Decided (the user, 2026-12-30 and 12-31), nothing built.** The library is to be built, not only tried (§10). The order: the switch to our own compiler; musl's stdio; the first optimisations; sharing a
program's own code ([shared-code.md](shared-code.md)); then the shared C library, as below. In the user's words: "Let's go with your proposed order. Do stdio before
then so we can be weaned off the old code. Keep the old loader format so we can do a/b testing while we optimize." So the older file
format, YAFF, and its loader stayed until the optimisations were done (they went on 2026-12-31), and musl is taken whatever this trial shows.

It continues [program-file.md](program-file.md) §8 and §9: the format is decided (FDPIC as its ABI says), and
this is the smallest thing that shows whether it works on our boards. Shared libraries
are for the Pico Plus 2 W, as programs are.

## 1. In short

- **The trial:** first a tiny library, then the C library as `libc.so.1`, each with two programs that use it at the same time.
- **What is new in the loader:** a program's code and data get an address each, a library is a second pair, and a routine in the box
  connects names. The privileged part still reads no symbol and no relocation.
- **What is new in the compiler:** register r9 holds the address of a module's data, and a function pointer points to a pair of words.
- **It saves memory from the fourth different program at once on** (§2); with two it costs 15 to 40 KB, with three nothing either way. The other reasons for it are repairs in one place and
  smaller files. More than four at once needs other work too: §11.

## 2. What it would save

Made again on 2026-12-31 by `sdk/tools/shared-sums.py`: the compiler at 01a27323 with its first two optimisations, musl as on main, today's `mail`, `irc`, Tetris and `cc`. The script's sums for today's programs are within 420 bytes of the files the linker makes.

**Counted** in the object files: code, constants, variables, relocations, each call, each access to a variable. **Worked out** from these counts: all that has to do with r9. **Estimated:** 54 bytes for each function a program names (16 for its jump, 8 for its pair,
30 for its name), and 30 for each of the 266 names that the library offers.

| | `mail` | `irc` | Tetris | `cc` | the library without maths |
|---|---|---|---|---|---|
| its own code and constants | 248,131 | 65,602 | 6,291 | 261,899 | 101,220 |
| taken from the C library today: code | 40,699 | 49,800 | 40,338 | 64,425 | |
| the same: data | 7,712 | 7,912 | 10,732 | 6,728 | 12,722 |
| functions it names in the library | 54 | 42 | 28 | 67 | |
| the change by r9, the names known (below) | +7,634 | +3,246 | +1,638 | -7,996 | -1,152 |
| the change by r9, the rule of before | +12,250 | +4,658 | +1,898 | -4,440 | +4,616 |

- **r9 gives and takes.** A variable is reached with fewer bytes, and r9 is loaded again after calls that can leave the module. Before, only the second was counted.
- **Which calls those are,** the compiler learns from the library's headers: only their functions are outside ([shared-code.md](shared-code.md) §4). Before, every call to another file counted. That is 4 KB less in `mail`.
- **The library has grown** by 31 KB of code with musl's stdio, and its data by 2.
- **Each program gets all of the library's data,** not only what it uses.
- **Maths, 92,666 bytes, is left out** and stays a static library, `libm.a`, but for 11 small functions that `printf()` and `strtod()` need.

All of it together, for programs that run at the same time:

| Programs at once | Static | Shared | |
|---|---|---|---|
| `mail` and `irc` | 432,884 | 472,921 | **40 KB more** |
| `irc` and Tetris | 192,147 | 222,705 | **31 KB more** |
| `mail` and `cc` | 645,094 | 660,584 | **15 KB more** |
| `mail`, `irc` and Tetris | 495,979 | 499,670 | **4 KB more** |
| `mail`, `irc`, Tetris and `cc` | 837,241 | 775,241 | 62 KB less |

**With few programs the library costs memory, and it starts to pay with the fourth different one.** It is 101 KB, a program uses 40 to 64 of it, and each needs all of its data. With two or three the most it can lose or win is under 1 % of the 8 MB.

**With more at once** (whether more than four can run: §11). "Small" is a different program each, with Tetris's figures (*assumed*: there are only four real ones):

| At once | Static | Own code shared | Library shared | Both | Both against own code only | With variables, heap and stack: static, both |
|---|---|---|---|---|---|---|
| 4: `mail`, `irc`, Tetris, `cc` | 837,241 | 819,933 | 775,241 | 775,241 | -44,692 | 4.60 MB, 4.53 |
| 6: these and 2 small | 963,431 | 945,155 | 828,739 | 828,739 | -116,416 | 4.82, 4.69 |
| 8: these and 4 small | 1,089,621 | 1,070,377 | 882,237 | 882,237 | -188,140 | 5.05, 4.84 |
| 8 small | 504,760 | 500,888 | 322,040 | 322,040 | -178,848 | 0.90, 0.72 |
| 4: two each of `mail`, `irc` | 865,768 | 448,406 | 837,794 | 501,769 | **+53,363** | 3.40, 3.04 |
| 6: and two of Tetris | 991,958 | 521,833 | 891,292 | 541,632 | **+19,799** | 3.62, 3.17 |
| 8: and two of `cc` | 1,674,482 | 858,221 | 1,442,434 | 833,165 | -25,056 | 9.19, 8.35 |

- **What counts is how many different programs run, not how many run.** Copies of one program share the library's code already, as part of their own. Each different small program more saves about 36 KB.
- **The heaps are much larger than all of this:** with eight different ones the library saves 4 % of what they take together.

- **What is left as reasons:** a repair in one file, and smaller files: `mail` 32 KB, `irc` 47, Tetris 39, `cc` 72 less on the card.
- **What would make it pay earlier:** a smaller library. The four programs together use 69 KB of it. If the rest, 24 KB or more (`scanf()`, `strftime()`, `strptime()`), stayed in a static part beside it, three programs would come out ahead by about 20 KB, but then a repair there wouldn't reach every program.
- **SOS's own code** that is in both `mail` and `irc` (lists, keys, the prompt) is 25 KB: less than the library, and a promise to keep.
- **Speed:** a call into the library costs four or five instructions more. In "strings", which makes 18,608 of them, that is 5 %.

**A program's own code** is another matter: it saves with the second copy already, and more than with the library shared as well. It comes first and has a note of its own, [shared-code.md](shared-code.md).

## 3. The files

A module is a program or a library: ELF, `ET_DYN`, OS/ABI 65, with one segment to read and run and one to read and write.

| | Program | Library |
|---|---|---|
| Note `SOS` (calls' version, heap) | yes | yes, its heap is ignored |
| `DT_NEEDED` | `libc.so.1` or none | the libraries it needs; none in the trial (§12) |
| `DT_SONAME`, `DT_HASH`, `.dynsym` | the names it takes, and symbols for its own sections | the names it offers, and the same |
| `DT_JMPREL` | refused | refused |
| `DT_PLTGOT` | required | required |

**`DT_PLTGOT` gives r9's value for a module.** The ABI has it in every module. GNU ld 2.47 leaves it out where there is no PLT, seen with
a small library, so a file made that way is refused with a message, or the library gets a symbol at that place. Ours always writes it.

**`DT_JMPREL`** is GNU ld's second table, for a lazy lookup of the PLT's descriptors. Linked with `-z now` there is only one table, as the
files tried show, so that option is required. Its list `.rofixup`, for programs that relocate themselves, is ignored.

**Relocations in the file**, all in the writable segment; any other number is refused:

| Number | Name | What the routine writes |
|---|---|---|
| 114, 115 | our own, `R_ARM_PRIVATE_2` and `_3` | the word there, moved by the base of the code's segment (114) or of the data's (115) |
| 23 | `R_ARM_RELATIVE` | refused in such a file: it doesn't say which segment |
| 21 | `R_ARM_GLOB_DAT` | the address of a name's data |
| 2 | `R_ARM_ABS32` | the same plus the word there: a pointer to another module's data in initialised data |
| 163 | `R_ARM_FUNCDESC` | the address of a function's one descriptor (§5) |
| 164 | `R_ARM_FUNCDESC_VALUE` | two words: the function's address, which is the symbol's plus the word there, and its module's r9. The second word's old content (0 or -1) means nothing |

- **Offered and foreign functions only have 163.** A static or hidden function's address in initialised data is 163 in the object file, but 23 in the
  finished one, pointing to the descriptor the linker made.
- **A label's address** (`&&label`) is plain code, never a descriptor: 23.
- **`R_ARM_COPY` (20)** is refused with a message of its own: GCC makes it when a program is built without `-fPIC`.

A weak name that nobody has gives 0, for a function too: not a descriptor with 0 in it, or the program's test for it would fail.

Everything is looked up at the start. The ABI's lazy lookup isn't built; it would need code that writes descriptors while the program runs.

## 4. In memory

```
shared:       | libc code, constants |                      one copy, made by core 0, a count of users
program A:    | code, constants | libc's data | A's data | heap ... | stack | arguments |
program B:    | code, constants | libc's data | B's data | heap ... | stack | arguments |
```

- **A module has two bases**, one for each segment. Which one an address moves with is said by its relocation, not by where it
  lies: the end of the last constant can be the address of the first variable (it was in a third of the random programs made for this), and the element
  before an array's first lies in no segment. Files of GCC's linker have only 23. They can be used in tests if their segments don't touch; SOS takes none.
- **Each program has the library's data for itself:** `errno`, stdio's buffers, the heap's lists, the time zone. That is 10 KB, half of it stdio's buffers and SOS's own calls. So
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

- **The routine's region** holds the routine and nothing else of the firmware. It leaves the table on every way out of a start: done, failed,
  killed, a fault inside it, core 1's reset.
- **The shared part** has an allocation of its own in steps of 32 bytes, cleared up to the last step, and lies in no program's region: an address
  in two regions faults.

**The check of pointers in calls gets a third range, for reading only.** A program may well pass a constant of the library to `write()`. But a
call that makes core 0 write through a pointer (`read()`, `stat()`, the clock) must never reach the library's code: core 0 is
privileged, no region stops it, and one program would change what all run. So the library's range is a third field of `box_mem_t`, from
which both the regions and the check are made, and "may it write there" is no, with a test.

**What all of it rests on:** nothing that a user controls goes into a shared part: no byte, no place, no size.

## 5. Who does what at a start

1. **Core 0** opens the program and works out its layout from the header, as now, with two bases. For OS/ABI 65 it leaves room in the data
   region for one library's data, whose size it reads from the library's header.
2. **Which library:** the trial knows one, at a fixed path in a directory of root's. Core 0 opens it if the program's note asks for
   libraries (the note's third word, kept free for this). The open file must be root's and writable by nobody else, and so must every
   directory above it; a link is refused. Otherwise the program doesn't start. A new library comes by a rename, never by writing into the old file.
3. **Is it in memory already?** Core 0 reads the library's file and compares its SHA-256 with those of the shared parts. The same: one user
   more. Another: a new part, hashed again from the bytes as they go into memory, and that hash is the one that is kept. **The shared part
   also keeps the first image of the library's data**, read-only, for the later starts: code and data are then always from the same file, and
   nothing but the hash needs a second reading. A cheaper sign that the file is unchanged (size, time) could replace that one later, but would only
   hold until the card is mounted again. The trial measures what the reading costs.
4. **Core 0 clears the memory, loads the parts**, and gives the routine a description: for each module its two bases, their lengths, and
   where its dynamic section is.
5. **The routine, in the box**, checks each table's bounds before it uses it, compares `DT_NEEDED` with the library's `DT_SONAME`,
   relocates the library's data, then the program's. A name that isn't found ends the start with that name in the message. Core 0 takes the
   name as it takes a program's output: range checked, cut to a length, control characters removed.
6. **The program starts** at its entry with r9 set to its own value; r0 to r2 as now. The routine reads that value (`DT_PLTGOT`); core 1 puts it
   into the register and uses it for nothing else. The ABI's load maps in r7 and r8 are not passed: they are for a program that relocates
   itself, and here that is done.

**The routine** grows from fixing addresses to searching names. Two rules stay, checked by the build: it calls nothing outside itself and has no
data. Its C code also runs on the PC under the sanitizers with the fuzzers, as on the board a mistake only shows as "damaged". A hostile table
can make it slow: a hash chain that loops is cut at the number of symbols, and a start takes turns and can be killed like a running program.

**Names.** The routine searches the library with its `DT_HASH`, then the program. **A program can't replace a library's function:** calls
inside the library are bound when it is linked. So a program's own `malloc()` serves the program alone, and `strdup()` still uses the library's;
they mustn't be mixed. C allows neither, but some programs do it; those stay static.

**One descriptor for each function.** Two pointers to `strcmp` must be equal, wherever they were taken. So for `R_ARM_FUNCDESC` the routine
makes one descriptor per function in a table in the program's data and finds it again by address. **Core 0 sets aside a fixed room for it**,
256 descriptors (2 KB), so that it never has to believe a number from the box; a program with more is refused with a message. Today `mail`, `irc`, Tetris
and the library take the address of no offered function at all (counted in their object files); `strcmp` given to `qsort()` would be one. The defining module asks for its own offered functions the same way; only static and hidden functions have a
descriptor made by the linker.

**Where a function's address crosses between program and firmware** it is plain code, with its Thumb bit, never a descriptor. There is one such
place, the entry in the file's header. No call of `src/native/abi.h` takes a function. `.init_array` and `.fini_array` aren't used by us and
their meaning differs between tools, so a file that has them is refused in the trial.

**The count of users is the one new way to harm others:** memory freed while somebody still runs in it. Core 0 keeps a list of shared parts:
hash, place, users, and "being loaded" or "ready".
- **A start while the part is still being loaded waits.** If the loading fails or is killed, the part goes, and whoever waited loads one itself: it waits for one other start at most (shared-code.md §5).
- **The reference is a field of the program's record**, set when it is taken and cleared when it is given back, so a second release
  does nothing. One release too many is the dangerous mistake: a kill during a failed start runs two paths.
- **It is given back together with the program's own memory**, in `core1_place_give()`, not by a mechanism beside it: after core 1 has emptied the
  place, and with no request of that program in work, as core 0 may still be reading a constant of the library for a `write()`.
- **When core 1 is reset it reports nothing.** Then core 0's own path (`core1_places_cut()`) is the report, once core 1 is held.
- **Test builds** fill a freed part with an instruction that faults and keep its memory back for a while, so that a use after the end shows.

The list is a pure module with a test of every order of starts and ends, and a fuzzer.

**Rights.** The library runs with its program's rights, no others, and a fault in it is that program's. It is read by core 0 as the system's file, so a user needs no right to it.
No variable, option or folder of a user names another library.

## 6. The compiler and its linker

| | Change |
|---|---|
| Own data | offset from r9 in place of an offset from PC. Constants beside the code stay with PC, but those with addresses in them lie in the writable segment and go by r9; before the compiler has seen which it is, by the table |
| Data of another file, also `extern const` | its address from the table at r9: the compiler can't know where it lies |
| A function's address | the address of a descriptor: r9 plus an offset for a static function, from the table for any other |
| A call through a pointer | r9 from the pair's second word, then a jump to the first |
| r9 over calls | saved in the frame, and loaded again after each call that may lose it (below) |
| Initialised data | function addresses there become relocation 163 |
| Linker | `-shared`, a name, a list of names to offer, `DT_HASH`, `DT_NEEDED`, PLT entries of 16 bytes, descriptors, the gap of §4 |
| Assembly in a program | one that names r9 is refused; after any other, r9 is loaded again, as it may hold a call |
| Runtime helpers | each module has its own, hidden: no call leaves the module for a 64-bit division |

**The rule for r9** (changed on 2026-12-31, [shared-code.md](shared-code.md) §4): every function gives r9 back as it got it, and loads it again after each call through a pointer and each to a function of the library, which the headers mark.
Before, it was each call except a direct one to a static function of the same file. Giving it back costs nothing: it is right at the start, and right again after each call that could lose it. A static
function called through a pointer, or written in assembly, counts as a call to outside. GCC's functions needn't give r9 back, but they are
never static in a file of ours. A function that calls only static ones doesn't save r9 at all.

A build switch chooses between this and today's PC-relative code. Static programs stay as they are, and the default stays static in the trial.

**Effort**, an estimate by the session that writes the compiler, from reading its code: about 150 lines in the generator, 400 in the
linker, about 3 hours of its time with checks and review. The generator is the small part: calls and addresses are each made in one or two
places. Of TinyCC's own linker for shared libraries little is usable: its PLT entries are ARM instructions, which the M33 can't run, it knows none
of the FUNCDESC relocations, and by reading it exports hidden names too.

**The order: GCC and GNU ld first.** Both make such files today, so the loader is proved before our compiler can write one. Then our
generator with our linker. (Our generator with GNU ld, planned before, doesn't work with short addresses by r9: GNU ld doesn't subtract the base, shared-code.md §4.)

## 7. The C library

- **musl's own dynamic loader isn't used**, nor its start code: §5 does that work, and `_start` in `sdk/start` stays.
- **What it offers is a list**, `libc.names`: the names in our headers. All else stays hidden. A name in the list is a promise as long as the
  file is called `libc.so.1`; so are the sizes of `FILE`, `struct tm`, `struct stat` and `jmp_buf`, and `time_t`, which
  gets 64 bits before this for that reason.
- **The runtime's word on the coprocessor** (#2104): each module has its own runtime, so the library has a second one. `_start` gets the bits in r3 and passes them on by one function that the library offers.
- **`errno` is a function's result** (`__errno_location()`), done on the local branch. `stdin`, `stdout`, `stderr`, `environ` and `tzname`
  are data that programs name, so they go through the table.
- **`setjmp`** is the one assembly file. Its two names are hidden today and must be offered. It saves r9 already; the caller loads its own again after the return, as after any call.
- **Pointers the library calls** (`qsort`, `bsearch`, `atexit`, stdio's functions) work by themselves once they are compiled this way.
- **stdio** is musl's by then.

## 8. Code in flash, later

Nothing in the shared part is written after loading, and it finds its data by r9. So it runs from any address, also in flash, without a change to
the file or the compiler. Core 0's list then says "in flash at" in place of "in PSRAM at". Missing for it are the things
in program-file.md §8: blocks, updates while it is in use, wear, and what a secured board says to unsigned code there. The trial puts nothing
into flash.

## 9. The trial

**These steps come after the five of [shared-code.md](shared-code.md) §6.** From there they have: r9 in the compiler, two bases and the routine in flash, the list of shared parts with its count, and the board run for all of it. What is new here: names and their search, the table of jumps, a second
module with its own r9, a third region, and the C library itself.

| Step | What | Passes when |
|---|---|---|
| 1. The idea | A library of one function and one variable, made by GCC and GNU ld, and two programs at once in the emulator script `sdk/tools/run.py`, which has to learn to hold several modules and take turns | one copy of the code, and each program counts in its own variable |
| 2. The awkward cases | the same with the list below | each prints what the static program prints |
| 3. Our compiler | our generator and our linker: a program by ours with a library by GCC, and the other way round | the same lines in all four pairs |
| 4. The loader in the firmware | a second module, names and the third region, behind a build switch: host tests, damaged files and fuzzers as for ELF, then the firmware in the emulator with the cases of step 4 | nothing damaged gets through; the other program goes on; no memory is missing at the end |
| 5. dev-4 | two programs in the library at once, one of them `irc`; a program that tries to write the shared code and the other's data | both tries fault, the memory comes back after the last user, and the times below |
| 6. The C library | `libc.so.1` from musl's parts and ours, in the emulator and on dev-4 | the C library's tests print the same as with `libc.a` |

**Steps 1 to 3 need no change to the firmware, so they can run beside the last steps of shared-code.md.** Step 4 needs only GCC's files, so it can run beside
step 3. The emulator script has no memory protection between modules, so it can't show that nobody writes the shared part: that is for steps 4 and 5.

**Cases of step 2:**
- *Function pointers:* `qsort()` with the program's comparison; compared across modules; a static function's pointer handed to the other
  module and called.
- *Initialised data:* a table of functions, one of labels, one of strings, a pointer to the other module's variable.
- *r9:* used after every kind of call; a turn of the other program between any two instructions, also inside a PLT entry and between the loads of r9
  and of the function's address; `setjmp()` in the program and `longjmp()` from a callback of the library.
- *Weak functions:* one that is missing and one that is there.

**Cases of step 4**, beside two programs at once where one ends, is killed or faults: one ends while the other's start reads the library's tables; one is killed in its own start while
another starts; the last user is killed while core 0 serves its `write()` of a library constant; core 1's reset with two users; a start that
fails after the reference was taken, then the same again; two starts at once with no copy in memory; `read()` into the library's code.

**Measured on dev-4** in step 6, against the same programs linked statically: the time of a start, first and second; memory with one, two and four programs; the
eight speed programs of the compiler's last run, each in several link orders: one build of zlib was three times slower than another with
the same number of instructions, and sharing moves code around.

**The library is decided, so these no longer end it. Work stops, and the user hears what was found and what it would take, when**
- steps 1 to 3 don't come out cleanly;
- speed: a program that uses strings and sorting gets more than 10 % slower, from the calls alone;
- start: a small program's second start takes over 50 ms longer than a static one's;
- safety, any of these: the privileged part must read symbols or relocations after all, or believe an address or a size that the routine
  gives; a writing call can reach the shared part past the one check; the count of users needs a release of its own or can't be tested
  in full; the routine can't be bounded in time, or not without calls and data of its own;
- effort: our compiler's part turns out to be much more than its estimate.

There is no limit for memory any more: §2 has what it costs with few programs and brings with many, and the user has decided knowing it. The other limits are decided too (the user, 2026-12-31).

**Not in the trial:** a second library, versions of names, `dlopen()`, loading by a program's own path, threads, C++, sharing a program's own
code, and the Pico 2 W.

## 10. Decided, and open

**Decided by the user:**
- 2026-12-30: the order. Optimisations, a program's own code, then the library.
- 2026-12-31: **the shared C library is built,** not only tried, though it saves no memory with few programs: "Lets commit to it now, I plan on running more concurrent programs and it will pay off then."
- 2026-12-31: the files are FDPIC from the start, also for a program's own code.
- 2026-12-31: a shared part counts toward nobody's `-m` (shared-code.md §9), and a command shows what is loaded and who uses it (§10 there).

- 2026-12-31: that command is `progmem`, and everybody sees everything in it.
- 2026-12-31: **libc won't be the only library.** For `pkg`, `unzip`, `man` and `tar` outside of the firmware, later: "there is a lot of shared code in screen management, decompression, and some of these can be packaged as libraries as well." §12.

**Open:** how many programs are to run at once: §11.

## 11. More than four at once

Nothing here is decided or built. Today it is four (`CORE1_PLACES`), scripts among them. *Board* is dev-4 on 2026-12-29, *worked out* goes on from there.

| | 4, today | 6 | 8 | |
|---|---|---|---|---|
| Fixed SRAM for the places | 4 KB | 6 | 8 | *board*, 1 KB each |
| Core 1's stack while any runs | 12 KB | 16 | 20 | 2 KB each and 4 KB |
| SRAM for the programs that run | 41 KB | 61 | 82 | *board*, 10.2 KB each: 7 KB for its record, the rest its open files |
| **SRAM more than today** | | **about 26 KB** | **about 53 KB** | *worked out* |
| PSRAM, all different, static | 4.6 MB | 4.8 | 5.0 | §2 |
| Part of core 1, if all compute | 1/4 | 1/6 | 1/8 | *board* for four: 4.1 times as long |
| Wait for the next turn, if all compute | 30 ms | 50 | 70 | turns of 10 ms. One whose wait is over comes before them all |

**1. SRAM decides.** With four real programs, two connections and four SSH sessions, 49 KB were left in one piece (*board*). Core 1's stack has become 24 KB smaller since, so it may be about 73 now (*worked out*; other changes since aren't in it).
- Six leave about 47 KB of that, and eight about 20. The firmware wants to keep 64 KB free for logins and TLS, so with everything open at once **neither fits without other changes.**
- With one session and no connection, 160 KB were left beside four small programs. Then eight fit.
- **8 KB of each record have left SRAM** (the user, 2026-12-31): the data of a call, the program's output and paths lie in PSRAM (psram.md §3.3). This row and the sums below are from before that. Passwords are no reason against it for today's programs: what one reads or writes is in its own memory in PSRAM anyway.
- **The services want the same SRAM.** An SSH session as a process takes about 54 KB in place of 30 (*estimated*, services.md). Both plans together have to be added up before either number is promised.

**2. PSRAM is enough if programs say what they need.** 8 MB lie in one piece at the start. A program that says nothing took 2 MB then, and three of those filled it, shared or not. Two of each of today's four need 9.2 MB static and 8.4 shared: neither fitted, because of `cc`'s 2 MB of heap. (Since 2027-01-01 the default is a heap of 1 MB, of which four fit, and `cc`'s is 1.5 MB.)

**3. Turns need no new rule, but new tests.** The order goes by the time each has had and looks through all places, whatever their number. The step from two to four broke the order that was there, so six and eight get the same mixed tests in the emulator first: computing, naps, bursts, each in every place.

**4. Core 0 serves one request of each program in a pass.** With eight that is twice as long a pass for shells and the network. Not measured beyond four; the limit by time that was planned for this (two-programs.md §4) may be needed then.

**5. Limits beside it:** two connections for the whole board; 12 open files for all ordinary users; a full screen each, so four SSH sessions and the console; three background jobs for each shell. More than five at once are therefore mostly jobs in the background.

**Recommended: aim at six,** after the library, with one run on dev-4 that measures SRAM with everything open. Eight only once the records are smaller. Until then new programs state their heap (`-heap-size`), which costs nothing and helps at once.

## 12. More libraries than libc

Nothing in the files, the loader or `progmem` may take libc for the only one, even while it is. What that means, and whether the screen code and zlib pay. *Counted* in object files of the r9 form, 2026-12-31.

**What changes against §3 to §5:**
- **A library may need others:** screen needs libc. Each file says it in `DT_NEEDED`, program and library alike. The loader collects them all before it takes any memory, each once, also in a circle. A program gets **at most four**, with a message for more.
- **Each has its own data in every program and its own r9.** The arena has the program's data, then that of each library. Calls between two libraries go the same way as from the program.
- **A name is looked up only in the libraries that the module itself names.** The search is in their order. If two of a program's libraries offer the same name, the linker refuses to make the program. At the start the first one is taken, as on Linux: asking all of them for every name would make each start longer.
- **The reference is a list of four** in the program's record, taken and given back together. A start that waits for one library while it holds another can't block anybody, as loading never waits for a user. If one fails, all are given back.
- **Marks:** each library's headers mark its functions as "outside", with one macro for all, not one for libc.
- **Start and end code** of a library (`.init_array`) stays refused. C libraries don't need it, C++ ones would.

**Whose they are:** a program that root starts has root's rights, as on Linux (the user, 2026-12-31), and a library runs with them. So:
- **A library in `/var/lib` that anybody but root can change is refused,** for every starter, by the test of shared-code.md §5, step 2. "Its own copy" is for programs only; for a library "no" means that the program doesn't start, and the message names the library. The same holds for the libraries that a library needs.
- **They are found by their bare name in `/var/lib`,** nowhere else: a name with a `/` is refused, there is no search path, no variable for one, and nothing beside the program is looked at.
- **One open file from the test to the last byte,** opened with the starter's rights. While it is open nobody can open it for writing, and what is being written can't be opened to be run (ext4.md §4.3). Root can still take the file from a user who starts a program: the read then says so, and the start fails.

**Where they lie:** `/var/lib/<name>.so.<number>`, root's, as libc. The number changes when old programs no longer work with it, and both files can be there. Each library is a package of its own, and a program's package names those it needs.
An update replaces the file by a rename, and `progmem` shows who still runs with the old one.

**When `/var/lib` is missing or damaged,** no program that needs a library starts. So what repairs an installation doesn't need one: getting files onto the board and installing a package stay in the firmware, as a static program lies on the card as well. An editor for such a case can be static, about 40 KB more on the card.

**What each library costs:**

| | libc | Screen: `view.c` and what it is built from | zlib |
|---|---|---|---|
| Code and constants, once | 101 KB | 55 KB: 24 for lists and prompts, 6 the input line, 11 the pager, 14 the editor | 65 KB: 32 to unpack, 33 to pack |
| Its data, in each program | 12.7 KB | 11.2 KB, as much as today | almost none |
| A region of the chip's eight | 1 | 1 | 1 |
| Read at each start (*worked out*, 1.2 MB/s) | 0.09 s | 0.05 s | 0.05 s |

- **Regions:** a program has two, the start takes one more, so five would be left. One is kept for code in flash: hence four.
- **Start time:** what the library reads more, the program's file reads less, but only the part that it uses. The 1.2 MB/s come from two starts on dev-4 with files of different sizes; hashing isn't in it.

**Do they pay?** By the sums of §2, with 54 bytes for each function a program names and 30 for each one offered (*estimated*):

| | Static | Shared | |
|---|---|---|---|
| Screen: `mail` alone | 50 KB | 61 | 12 KB more |
| `mail` and `irc` | 80 | 64 | **16 KB less** |
| each different program more with lists | +24 or more | +2 | 22 KB less |
| zlib: one that only unpacks (`unzip`, `man`) | 32 | 66 | 34 KB more |
| two different ones that only unpack | 64 | 67 | 3 KB more |
| one that packs and unpacks (`tar`, `pkg`) | 65 | 67 | 2 KB more |
| two different ones of these | 130 | 68 | 62 KB less |

- **The screen library pays from the second different program on,** earlier than libc, as each program uses most of it. It is the better second library. Its pager and editor are what a native `edit` and `less` would need.
- **zlib saves memory only when two programs that pack run at once.** That is rare: these run for seconds. Its gain is on the card, 32 to 65 KB for each program, and that a repair in zlib is one file. Unpacking alone as a library of its own would pay from the second program, but nobody else has zlib in two parts.
- **Copies of one program** gain nothing from either, as for libc.

**To be done first for the screen library:** this code gets settings when it is built (`PROMPT_STOP_KEY`, and `LINEEDIT_MAX`, 510 in `irc` and 256 in the firmware). In one shared file these have to be values that the program hands over. (Done: the key follows from what Ctrl-C does in the program, and a line has a limit, `lineedit_limit()`.) And its functions become a promise: today a change of `view.h` rebuilds two programs, then it breaks installed ones. zlib's functions have been the same for decades.

**Order:** libc as planned, but with the list, the names and `DT_NEEDED` for four from the start, and one test with a small second library that needs libc. Then screen. zlib when the first of the archive programs leaves the firmware.
