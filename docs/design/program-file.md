# The file of a native program: ELF

Status (2026-12-30): **the loader and GCC's programs are built (steps 1 and 2 of §7), and ran on a Pico Plus 2 W.** Decided: a standard
format and none of our own; plain ELF first; then shared libraries, shared code and code in flash, with the FDPIC ABI (§8). It replaced YAFF, the format of the
compiler before ours ([native.md](native.md) §6, §12.1), whose loader went on 2026-12-31.

## 1. In short

- A program is a **static, position-independent ELF file** (`ET_DYN`), as GCC and GNU ld make today with options alone.
- **Code finds its data relative to its own address.** The whole program moves as one piece; no register is set aside.
- The only relocation is `R_ARM_RELATIVE`, and only in writable data. Code is never patched.
- The privileged part reads the ELF header, the program headers and one note. The addresses are put in inside the box.
- What isn't in this subset is refused with a plain message. The file stays one that `readelf`, `objdump` and `gdb` take.

## 2. What exists for a processor without an MMU

| | ELF, relative to PC | ELF with the ARM FDPIC ABI | bFLT |
|---|---|---|---|
| Who uses it | static PIE on Linux; GCC, GNU ld | Linux on Cortex-M | uClinux, Linux without an MMU |
| Code and data | a fixed distance apart | each placed on its own | a fixed distance apart, or a table of addresses |
| Data is found by | the instruction's address | r9 | absolute addresses, or a table |
| A function pointer is | the address | the address of a descriptor: entry and r9 | the address |
| Calls | as always | r9 is the caller's to restore after each | as always |
| Code of two copies | twice in memory | once | twice; once with the table |
| Our GNU ld 2.47 | links it | refuses: "unsupported relocation" | makes ELF; `elf2flt` converts it |
| `readelf`, `gdb` | yes | yes | no: a separate ELF for `gdb` |
| Stack, heap, version | stack standard, the rest in a note | the same | stack; for the rest five reserved words |

**Size**, with GCC 16.2 for the Cortex-M33, 52 of our own source files, code and constants, tables of addresses not counted.
Speed wasn't measured.

| | -O0 | -O1 | -O2 | -Os |
|---|---|---|---|---|
| fixed addresses | 61,320 | 39,150 | 43,146 | 33,795 |
| **relative to PC** | **62,860** | **40,854** | **44,780** | **35,183** |
| r9, function pointers as always (§8) | 63,380 (+0.8 %) | 40,912 (+0.1 %) | 44,836 (+0.1 %) | 34,875 (-0.9 %) |
| FDPIC | 65,222 (+3.8 %) | 42,670 (+4.4 %) | 46,560 (+4.0 %) | 36,935 (+5.0 %) |

**What others do:**
- **Zephyr's LLEXT** loads ELF of several kinds (objects, partly linked, shared) into the kernel's world and links it there by
  symbol names. An extension's author is trusted: its documentation warns of running code from an untrusted file. It answers
  another question than ours.
- **Tock** runs programs it doesn't trust, from flash, with data by r9 and plain function pointers, built with GCC's
  `-msingle-pic-base -mpic-register=r9 -mno-pic-data-is-text-relative`. Its documentation calls that FDPIC, but it has no
  descriptors. A tool turns the ELF into a format of Tock's, and each program's own start code puts its addresses in.

**Why relative to PC now:** it is what TinyCC's ARM generator already does, so the least new code in the compiler; GCC's programs
need no other linker; constants can be read-only without the compiler knowing where the linker will put them; and GNU ld can link
our compiler's objects, which checks our linker. It can't share code or leave it in flash: that is §8.

## 3. The file

| | |
|---|---|
| Header | 32 bits, little-endian, `ET_DYN`, `EM_ARM`, EABI version 5, OS/ABI 0; the program headers right behind it, at most 12 |
| Entry | in a segment that runs, with its Thumb bit |
| `PT_LOAD` | at most four, in ascending order, not overlapping, the first below address 32: first those that aren't writable (code, constants, relocations), which are whole in the file, then the writable ones, if any. None both writable and executable |
| Alignment | `p_align` a power of two up to 4096. Writable data starts in an MPU grain (32 bytes) that holds nothing of the part before it |
| `PT_DYNAMIC` | whole in one part's bytes from the file. `DT_REL`, `DT_RELSZ`, `DT_RELENT` = 8; other entries are ignored, except those refused below |
| Relocations | the table inside what was loaded or cleared. `R_ARM_RELATIVE` only, in the file's writable data and `.bss`, at any address: a packed structure's pointer isn't on a word |
| `PT_GNU_STACK` | its size is the stack (`-z stack-size`); 0 or no header: 32 KB; less than 4 KB is raised to that. Its execute flag is ignored: the stack never runs |
| `PT_NOTE` | ours, below, alone in its header: the first header of exactly 28 bytes is taken for it. Others are ignored, no list of notes is walked |

**Our note**, 28 bytes: name `SOS`, type 1, three words:
1. the version of the calls ([native.md](native.md) §5), now 1;
2. the heap the program wants in bytes, 0 for no wish;
3. how it finds its data: 0, relative to PC. The loader refuses any other value but the mark below, so §8 can add one.
   Its highest bit (`SOS_NOTE_OWN_CODE`) is kept for a program whose code is never to be shared with other copies of it
   ([shared-code.md](shared-code.md) §5). Nothing sets or reads it yet, and a file that has it is refused.
   The next bit (`SOS_NOTE_PRIVATE`), also in a library's note: no copy of this file's code is written to flash. It is for the
   file's own code only: a marked program with an unmarked library keeps its own part out. Older firmware refuses such a file.
   Our linker sets it with `-private-code`.
   The one after that (`SOS_NOTE_RUNS_LINES`), in a program's note alone: it may run command lines ([program-lines.md](program-lines.md)).

It comes from the start code, not from the compiler: the version belongs to the headers a program was built with. A file without
it is refused as "not built for SOS". A static Linux program would otherwise start, and fault.

**The heap's number** (`-heap-size=N`): our linker writes it over that word of the start code's note. For GCC the note is a source file
built with each program (`sdk/start/note.c`) and takes it as `-DSOS_HEAP=N`; `sdk/tools/gcc.sh` does that. A symbol set at the
link doesn't work there: GNU ld takes its value for an address, and refuses an address in a part that can't be written.

**Refused**: another machine or kind of file; one that asks for another loader (`PT_INTERP`), or for a library (`DT_NEEDED`) in an image without shared libraries ([shared-code.md](shared-code.md) §11); thread-local data
(`PT_TLS`); relocations in code (`DT_TEXTREL`); `DT_RELA`, packed tables (`DT_RELR`, Android's), a table for calls to a library (`DT_PLTRELSZ`) and any other relocation; a segment both writable and
executable; an unknown version or way to find data; numbers that don't fit the file, the arena or each other ("damaged").
Each has its own message, except what only the routine in the box sees (`DT_NEEDED`, `DT_TEXTREL`, the relocations): that is "damaged" too.

**Other linkers:** LLVM's `ld.lld` makes files that are taken (`-fuse-ld=lld` for `sdk/tools/gcc.sh`). A build id or another note
beside ours makes a file "not built for SOS", as GNU ld puts all notes under one header.

Nothing says that a program needs floating point: the unit is open to every program (native.md §4).

## 4. In memory

```
arena: | code, constants, relocations | data, .bss | heap ... | stack | arguments |
       |<------- read, run --------->|<---------- read, write --------------------->|
```

- The program's addresses start at 0, and everything in it moves by one number, the **base**, as the distance between
  code and data is the file's. A file in two parts has two (§8.1).
- **The protection's two regions** meet at the start of the writable data, rounded down to 32 bytes.
- **Constants are read-only**, which YAFF couldn't do. They can be run too, as they share a region with the code; so it is today
  for constants inside code. Constants that hold addresses lie in the writable data.
- **`.bss`** is what a writable segment's memory has beyond its file part.
- **Nothing left over is readable:** core 1 clears the whole data region and core 0 the whole code region before the program is loaded,
  also what lies between two parts.
- **The base is a multiple of the largest `p_align`**, 32 at least. That costs up to 4 KB in front of the program, which is counted in
  the arena a program with a heap wish gets, and so in the message when there isn't that much memory.
- **Constants with addresses stay writable** as long as the program runs; Linux closes them after the start (RELRO). Here the routine runs
  with the program's own rights and can't. Known, and left for §8, where they are per copy anyway.
- **GNU ld's own page of 64 KB** would leave a hole of up to that size, so such a file is refused with the option to use.

## 5. Who does what

**Privileged, core 0**, from the first 436 bytes of the file and the note:
- one pure function says what goes where, or why not. All sums are in 64 bits, as today; it reads no relocation and no
  dynamic section;
- it checks that the dynamic section lies whole in what is loaded, without reading it;
- it gives **where each part goes, and one base** for all of them. §8 adds a second base and changes none of what lies around it;
- nothing of the layout is read from the file twice. A read that comes back short ends the load.

**In the box, unprivileged:** the fix-up routine reads the dynamic section to its end, then checks that the whole table lies in what
was loaded, before the first word is written. For each entry, read once, it checks the kind and that the place lies in the file's
writable data, not in the heap or on the stack, where its own description is; then it adds the base to the word there. **It can't run long:**
both tables lie in the program's memory, and it ends at the first entry that isn't one, as cleared memory isn't; and like any program it is
ended by Ctrl-C and `kill`. The word itself isn't checked: a
wrong one hurts this program only, like a wrong pointer of its own. A damaged table ends as "damaged", or as a fault of the
program.

**A program starts** with argc, argv and the environment in r0 to r2, as now. r9 holds nothing.

**r3 says what the chip has that this program may use,** one bit each, as `HWCAP` does on Linux (since 2026-12-31, #2104). Bit 0
(`SOS_HAS_DOUBLES`, `native/abi.h`): the double-precision coprocessor. All other bits are reserved and 0. Firmware from before gave 0 in
r3, so a program that looks first runs there too, and in the emulator.

**Both formats side by side** until the switch: the magic number chooses. Starting by name (`BYNAME_NATIVE_MAGIC`) gets the
second one.

## 6. Programs made by GCC

`sdk/tools/gcc.sh [-heap-size=N] [-stack-size=N] <gcc's arguments>` makes one, with options alone and the startup code, not the C
library. What matters of them: `-fPIE -fvisibility=hidden -Wl,-pie,--no-dynamic-linker`, `-z text`, `-z noseparate-code`, pages of 32
bytes, `-z stack-size`, `--build-id=none`.

- **The heap** in one line: `sdk/tools/gcc.sh -heap-size=65536 -O2 hello.c -o hello`. Without the script: compile `sdk/start/note.c` with
  `-DSOS_HEAP=65536` and link it in.
- `-z text` makes the linker refuse what would need patched code.
- A linker script with `PHDRS` loses the stack size, so none is used.
- newlib isn't built this way; our C library is, once compiled with these options.

These programs are the tests' input, and the check of what our compiler writes (`sdk/tools/apart.py` checks its files too).

## 7. Cost and tests

- **Only builds with native programs** pay: the Plus 2 W by default. In the Pico 2 W's image only the look at a file's first bytes grows, so
  that it says of an ELF file that it can't run it, too.
- **The loader:** about 1,900 bytes of layout (-Os) and 462 of fix-up routine in the Plus 2 W's image. YAFF's half, 1,664 bytes, went on 2026-12-31. No static RAM.
- **In a program's memory:** its relocations stay, 8 bytes each. The compiler, the largest, has about 900.

**Tests:**
- the layout and the routine on the PC, with files by GCC and by hand: each refusal, each number at its limits, cut-off files,
  one or several segments, unaligned places;
- a fuzz target for all of it: header and note with the layout, then the routine over memory of exactly the size it was told, the two parts
  of a file that has two each in memory of its own;
- **what tells on a bad file:** relocations at the routine, the heap, the stack, the arguments, the table itself, and near 2^32; an entry
  without its Thumb bit or between two parts; a hole in the code region, over memory that was used before. Each check was taken
  out once, and a test failed;
- four examples and eleven hostile programs of the box (`sdk/tests/hostile`) in the emulator (`tests/qemu/test_programs.c`), from GCC's
  files and from our compiler's when it is there;
- **on dev-4, 2026-12-30:** examples, the hostile programs, files spoiled in six ways, a program that wants more memory than there is, an ELF
  program beside a YAFF one, Ctrl-C and `kill` during a start; a program of 1.6 MB with 100,000 addresses took about a second to start and run.
  The memory came back each time. `mail`, `irc` and `cc`, YAFF files, start as before.

**Steps:** (1) the loader with its tests; (2) the start code's note and GCC's `hello`; (3) the switch, with our compiler (done);
(4) YAFF goes (done).

## 8. The next step: shared code, and code in flash

Both ask for the same thing: code and data that lie anywhere, each on its own. Then two copies of a program use one copy of the code,
and the code may stay in flash while the data is in PSRAM. Relative to PC that can't be.

**Decided (the user, 2026-12-30): FDPIC as its ABI says.** Shared libraries are wanted, first the C library and SOS's own code, and
that needs what it has: a function pointer that brings its library's data address with it. So it is ELF with OS/ABI 65, and:

| | |
|---|---|
| Size against PC-relative | +4 to 5 % code, and 8 bytes per descriptor |
| r9 | the data's address, set by the caller for each call through a pointer, restored after calls |
| Function pointers | descriptors, so the start, `qsort`, `atexit` and signals follow |
| The generator (TinyCC) | data by r9, descriptors, r9 saved and restored, four new relocations |
| The file | `R_ARM_RELATIVE`, `R_ARM_FUNCDESC_VALUE`, or the list `.rofixup`; a load map in r7 |
| The loader | two bases; descriptors, or the map and the program's own start code |
| Linker for GCC's programs | another build of GNU ld, for its FDPIC target: tried (§9.3) |

The other way was r9 set once at the start, with function pointers as always: within 1 % of the size and less work, but with one table of
addresses for the whole program, so without libraries. The first part of it is built: a program in two parts, still with its own
copy of everything (§8.1).

**What comes with it:**
- **Constants with addresses in them** can't be shared: the addresses differ per copy. They stay in each copy's data, as in §4.
  Plain constants are shared. The compiler must know at each access whether a thing lies beside the code or in the data. For an
  `extern const` it can't, so it takes the address from the table, as GCC does: one more load.
- **A value on the border** between code and data must belong to one of them, so the two get a gap in the file's addresses.
- **Several copies at once:** the code needs a count of its users and goes when the last one ends. Two copies are the same program if
  they come from the same unchanged file. That is a question of rights, so it goes by the content's hash, not by name, place or time:
  otherwise one user's file becomes another's code.
- **The fix-up routine** no longer fits behind the code, which isn't written any more: it runs in the firmware's flash (native.md §4).
- **The protection:** the code's region covers exactly this program's code, in PSRAM or flash; its grain is 32 bytes in both. The
  number of regions stays.

**Code in flash** (`src/core/codearea.c`, `src/native/codecopy.c`; the Plus 2 W; `SOS_CODE_IN_FLASH=OFF` leaves it out). A file whose code can be
shared (shared-code.md §5) starts from PSRAM, is copied to flash behind that, and runs from there at later starts. No address is written into
flash: the code finds its data by r9.
- **The place:** 6 MB from 0x9f0000, behind the firmware's two images, mapped at 0x10800000. There is no table that could break: each copy
  has a header, which is written last, and a boot finds the copies by their headers.
- **A start that takes a copy** compares every byte of it with the file on the card, and the file's hash. Only what is equal runs; otherwise
  the code goes to PSRAM, and a copy with the file's hash but other bytes is erased. So such a start still reads the file. A start beside a
  program that runs the code already joins it, as in PSRAM (shared-code.md §5).
- **The writer** copies one file at a time, a sector of 4 KB a second, and keeps only that one in memory. It gives the memory back if a start
  needs it. A short program that ends meanwhile is copied after a later start.
- **Updates:** a new file is another copy. The old one stays while a program runs from it, and goes when its room is needed.
- **While flash is written** nothing can run from it. Core 1 is paused for that, wherever its program lies.
- **Wear:** the next copy goes behind the last one, round and round, and no more is erased in a day than the whole area, on average, after one area's
  worth at each start of the board. What was used longest ago makes room.
- **How much each is used** (`progmem -v`, `src/core/codeuse.c`): starts, those from flash and the last use, for 64 files, by the code's key and in PSRAM
  only. Counted when a program has its code and its libraries, so a start whose file can't be loaded doesn't count.
- **Firmware updates:** nothing is copied or emptied during `update install` and the trial of new firmware.
- **Who has the board and a cable can read the copies,** also with an encrypted card. `SOS_NOTE_PRIVATE` (§3) keeps a file out, root's
  `progmem empty` erases all, and so does `shred`. This holds for a secured board too.
- **Root's switch:** `progmem flash off`, a saved setting, on when never set. Off, nothing is copied, a copy under way is given up, and no start gets
  a copy or joins a program that runs from one; that program runs on. A start that is comparing at that moment reads the file again, for PSRAM; one that
  has its code or a library's by then keeps it. The copies stay, and `progmem empty` works. On again, they are compared and used.
  Settings that are stored and can't be read count as off: somebody may have turned it off so that no code can be read.

Measured on a Plus 2 W at 218 MHz (2027-01-01), over SSH, medians of 8 starts:

| | from PSRAM | from flash |
|---|---|---|
| `irc --help`, first start | 184 ms | 167 ms |
| `mail` without an account, first start | 370 ms | 318 ms |
| `cc -v`, first start | 416 ms | 374 ms |
| PSRAM that Tetris takes, with the C library | 222 KB | 94 KB |
| eight programs that only compute | 100 % | 99.4 to 102.4 % of the time |

- **Starts until all runs from flash:** irc, mail, cc and Tetris started in turn, 5 s between the end of one and the next start, with nothing in flash: the 4th, 6th, 9th and 3rd start of
  each, 195 s after the first of all.
- **The network meanwhile:** no ping lost. Sending 2 MB to the board took 5.7 s, 6.0 s during copying, and 13.3 s beside `progmem empty` (632 KB, 13 s).
- **Resets** in the middle of copying and erasing (14, by `crash panic`, all but one at 150 MHz): no damaged copy afterwards.
- **Power cuts** by the plug (6, at 218 MHz): no damaged copy, every program right afterwards, the card writable. The four during copying came
  in time; for the two during erasing the board can't tell, as the headers go first.
- **Not tested on a board:** `sd format` during a copy, and the part of `shred` that erases the area.

**What §3 to §5 leave open for it:** the note's third word, the OS/ABI byte that is checked, and the parts with a base. PC-relative
files go on working beside it.

**Outside the loader, these places assume that code and data lie side by side in the program's arena.** They stay as they are now:

| Place | Assumes |
|---|---|
| `src/native/run_core1.c`, `run()` | the code's start is the arena's start, for the description the routine gets |
| `src/native/run_host.c`, `load_step()` | the same, for all it copies: code, data, arguments |
| `src/native/run_host.c`, `native_row()` | a program's memory is from its code's start to its data's end |
| `src/core/core1_places.c`, `core1_place_part()` (test builds) | the code runs from the arena's start to the data |
| `src/native/box_check.h`, `box_mem_t` | says so in its comment; its code takes any two spans |

### 8.1 A program in two parts

Our compiler makes one unless `-mno-fdpic` is given. The file has OS/ABI 65 and version 0 of it; all of §3 holds but this:

| Part | What the loader accepts |
|---|---|
| Dynamic section | must be there, in the part that can't be written. `DT_PLTGOT` says where r9 points: on a word, from the data's start to its end |
| Relocations | the table is in the part that can't be written too. 114: the word there moves with the code; 115: with the data; 164: a descriptor, a code address and then r9. No other |
| `R_ARM_RELATIVE` (23), or a dynamic section elsewhere | refused, with words of its own: SOS's compiler didn't make this file |
| Code and data | may be any distance apart in the file, none included; the memory has them one behind the other |

- **Why not 23:** its word alone says where an address points to. The address behind the last constant can be that of the first datum, and
  one just before an object lies in no part. The compiler knows which object was meant, so the file says it. 114 and 115 are numbers of our
  own. GCC's files of this form have 23, so they aren't taken.
- **Two bases:** the code's as in §4. The data's is the smallest for which the data comes behind the code with its alignment.
- **r9** at the start is the data's base plus `DT_PLTGOT`. The routine finds it, in the program's memory and with its rights: a wrong
  one hurts this program only.
- **Privileged code reads nothing more than before:** the OS/ABI byte, and whether the dynamic section lies in the first part.

## 9. Shared libraries, a sketch for the FDPIC step

**The loader is built** as [shared-code.md](shared-code.md) §11 says, behind a switch; what follows is the sketch from before. First the C library and SOS's own code for programs (`sdk/view`, the parts of `src/` it uses).

### 9.1 What they save

Code and constants in bytes, -O2, of the programs as the compiler before ours built them. The linker takes a library's files whole, and
the compiler's runtime (`rt_builtin`) is one large file: a runtime cut finer would save part of this without any sharing.

| | its own | SOS's code | C library, start and calls | compiler's runtime | all |
|---|---|---|---|---|---|
| Tetris | 5,295 | 1,132 | 22,167 | 12,246 | 40,840 |
| `irc` | 29,681 | 29,804 | 23,168 | 12,246 | 94,899 |
| `mail` | 156,990 | 48,605 | 25,141 | 12,246 | 242,982 |
| `cc` | 2,459,320 | 7,026 | 28,188 | 17,976 | 2,512,510 |

- **In memory** a shared C library saves about 35 KB for each program after the first, so about 100 KB with four at once, of 8 MB. SOS's code
  saves up to 30 KB more when `mail` and `irc` run together. The +4 % of FDPIC takes some of it back: 10 KB for `mail`.
- **Two copies of one program** save more: the whole code, 2.5 MB for a second `cc`.
- **On the card and in loading time** the same bytes count per program. A small program gains most: Tetris would shrink to a sixth.
- **The better reason is updates:** a mistake repaired in the library is repaired in every program, without building each again.
- Each program still needs the library's data for itself: about 5 KB, most of it the buffers of `sos.c`.

### 9.2 How it could work

| Question | Proposal |
|---|---|
| Who finds a library | a **small dynamic linker in the box**, in place of today's fix-up routine: it reads the names (`DT_NEEDED`), looks symbols up and puts addresses in, with the program's rights |
| Who loads it | **core 0**, asked by a call with a name: it opens the file, lays it out with the function it has for programs, and answers with where the parts are (FDPIC's load map). The privileged part reads no symbol and no list of names |
| Until when | all at the start, nothing looked up later; the call is closed before the program's own code runs |
| Where it lies | code in PSRAM, one copy with a count of its users, or a copy in flash, as a program's (§8). Data in each program's own data region |
| The protection | one region more per library, for its code. A program uses two today and the chip has eight, so **four libraries at most** would leave two in reserve |
| Which file | one fixed directory of root's, by a name with a number: `libc.so.1`. The number goes up when old programs would no longer run with it |
| Updates | the new file goes in by a rename. Programs that run keep the copy they have, new ones get the new one: two copies for a while. Which copy is the same goes by the content's hash |
| Trust | a library runs with the rights of whoever starts the program. So the directory and the file must be root's and writable by nobody else, or it isn't loaded; and nothing a user sets (a variable, the program's directory) names another place |
| Programs without libraries | go on as they are, static |

### 9.3 Open

- Whether the runtime's helpers go into the C library or stay in each program.
- What the library shows: today every name in it is hidden, on purpose. A list of what programs may use is a promise to keep.
- How large the dynamic linker gets, and what a start costs: one search in a hash table for each name used.
- An export table for `sdk/view` ties programs to SOS's own code. Perhaps it stays static until it has settled.
- **GNU ld as the check: works.** GNU ld 2.47 built for `arm-none-uclinuxfdpiceabi` (two minutes; `-m armelf_linux_fdpiceabi`) links what
  the GCC we have makes with `-mfdpic`: a program, a library, and a program that uses it, all marked OS/ABI 65, in our 32-byte pages. Read with
  `readelf`, not run. A program with `-pie` gets `R_ARM_RELATIVE`, `R_ARM_FUNCDESC` and `R_ARM_FUNCDESC_VALUE`; with a library also
  `R_ARM_GLOB_DAT` for its data. Linked `-static` it gets the list `.rofixup` instead, but is no longer `ET_DYN`.

## 10. Sources

- ARM FDPIC ABI 1.0: github.com/mickael-guene/fdpic_doc, `abi.txt`.
- bFLT: Linux `include/linux/flat.h` and `fs/binfmt_flat.c`; github.com/uclinux-dev/elf2flt.
- Zephyr: `doc/services/llext`. Tock: `doc/compilation.md` of the Tock book, and libtock-c's `userland_generic.ld`.
- Relocations and the static base: Arm's "ELF for the Arm Architecture" (AAELF32) and AAPCS32.
