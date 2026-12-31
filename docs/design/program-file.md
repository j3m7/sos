# The file of a native program: ELF

Status (2026-12-30): **the loader and GCC's programs are built (steps 1 and 2 of §7); not yet run on a board.** Decided: a standard
format and none of our own; plain ELF first; then shared libraries, shared code and code in flash, with the FDPIC ABI (§8). It replaces YAFF ([native.md](native.md)
§6, §12.1), which the loader goes on taking until our own compiler has taken over.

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
| Header | 32 bits, little-endian, `ET_DYN`, `EM_ARM`, EABI version 5, OS/ABI 0; the program headers right behind it, at most 8 |
| Entry | in a segment that runs, with its Thumb bit |
| `PT_LOAD` | at most four, in ascending order, not overlapping, the first below address 32: first those that aren't writable (code, constants, relocations), which are whole in the file, then the writable ones, if any. None both writable and executable |
| Alignment | `p_align` a power of two up to 4096. Writable data starts in an MPU grain (32 bytes) that holds nothing of the part before it |
| `PT_DYNAMIC` | whole in one part's bytes from the file. `DT_REL`, `DT_RELSZ`, `DT_RELENT` = 8; other entries are ignored, except those refused below |
| Relocations | the table whole in one part's bytes from the file. `R_ARM_RELATIVE` only, in the file's writable data and `.bss`, at any address: a packed structure's pointer isn't on a word |
| `PT_GNU_STACK` | its size is the stack (`-z stack-size`); 0 or no header: 32 KB; less than 4 KB is raised to that. Its execute flag is ignored: the stack never runs |
| `PT_NOTE` | ours, below, alone in its header: the first header of exactly 28 bytes is taken for it. Others are ignored, no list of notes is walked |

**Our note**, 28 bytes: name `SOS`, type 1, three words:
1. the version of the calls ([native.md](native.md) §5), now 1;
2. the heap the program wants in bytes, 0 for no wish;
3. how it finds its data: 0, relative to PC. The loader refuses any other value, so §8 can add one.

It comes from the start code, not from the compiler: the version belongs to the headers a program was built with. A file without
it is refused as "not built for SOS". A static Linux program would otherwise start, and fault.

**The heap's number** (`-heap-size=N`): our linker writes it over that word of the start code's note. For GCC the note is a source file
built with each program (`sdk/start/note.c`) and takes it as `-DSOS_HEAP=N`; `sdk/tools/gcc.sh` does that. A symbol set at the
link doesn't work there: GNU ld takes its value for an address, and refuses an address in a part that can't be written.

**Refused**, each with its message: another machine or kind of file; a library (`PT_INTERP`, `DT_NEEDED`); thread-local data
(`PT_TLS`); relocations in code (`DT_TEXTREL`); `DT_RELA`, `DT_JMPREL` and any other relocation; a segment both writable and
executable; an unknown version or way to find data; numbers that don't fit the file, the arena or each other ("damaged").

Nothing says that a program needs floating point: the unit is open to every program (native.md §4).

## 4. In memory

```
arena: | fix-up routine | code, constants, relocations | data, .bss | heap ... | stack | arguments |
       |<------- read, run -------------------------->|<---------- read, write --------------------->|
```

- The program's addresses start at 0, and everything in it moves by one number, the **base**. The routine goes before the
  program, as the distance between code and data is the file's.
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

**Privileged, core 0**, from the first 308 bytes of the file and the note:
- one pure function says what goes where, or why not. All sums are in 64 bits, as today; it reads no relocation and no
  dynamic section;
- it checks that the dynamic section lies whole in what is loaded, without reading it;
- it gives **where each part goes, and one base** for all of them. §8 adds a second base and changes none of what lies around it;
- nothing of the layout is read from the file twice. A read that comes back short ends the load.

**In the box, unprivileged:** the fix-up routine reads the dynamic section to its end, then checks that the whole table lies in what
was loaded, before the first word is written. For each entry, read once, it checks the kind and that the place lies in the file's
writable data, not in the heap or on the stack, where its own description is; then it adds the base to the word there. **It can't run long:**
both tables were loaded whole, so together they are no longer than the file; and like any program it is ended by Ctrl-C and `kill`. The word itself isn't checked: a
wrong one hurts this program only, like a wrong pointer of its own. A damaged table ends as "damaged", or as a fault of the
program.

**A program starts** with argc, argv and the environment in r0 to r2, as now. r9 holds nothing.

**Both formats side by side** until the switch: the magic number chooses. Starting by name (`BYNAME_NATIVE_MAGIC`) gets the
second one.

## 6. Programs made by GCC

`sdk/tools/gcc.sh [-heap-size=N] [-stack-size=N] <gcc's arguments>` makes one, with options alone and the startup code, not the C
library. What matters of them: `-fPIE -fvisibility=hidden -Wl,-pie,--no-dynamic-linker`, `-z text`, `-z noseparate-code`, pages of 32
bytes, `-z stack-size`, `--build-id=none`.

- `-z text` makes the linker refuse what would need patched code.
- A linker script with `PHDRS` loses the stack size, so none is used.
- newlib isn't built this way; our C library is, once compiled with these options.

These programs are the tests' input until our compiler writes files, and stay as the check of it.

## 7. Cost and tests

- **Only builds with native programs** pay: the Plus 2 W by default. The Pico 2 W's image doesn't change.
- **YAFF's loader:** 1,520 bytes of layout and 216 of fix-up routine (-Os), and both fall away at the switch. **ELF's:** 1,912 and
  about 240 more in the routine, which has both formats now. With -O2, as the image is built, the two formats together take 2,777 bytes
  more than YAFF alone did, and 1,850 go with it. No static RAM.
- **In a program's memory:** its relocations stay, 8 bytes each. The compiler, the largest, has about 900.

**Tests:**
- the layout and the routine on the PC, with files by GCC and by hand: each refusal, each number at its limits, cut-off files,
  one or several segments, unaligned places;
- two fuzz targets: header and note with the layout; the dynamic section and relocations with the routine, over memory of
  exactly the size it was told;
- **what tells on a bad file:** relocations at the routine, the heap, the stack, the arguments, the table itself, and near 2^32; an entry
  without its Thumb bit or between two parts; a hole in the code region, over memory that was used before. Each check was taken
  out once, and a test failed;
- four examples and eleven hostile programs of the box (`sdk/tests/hostile`) in the emulator (`tests/qemu/test_programs.c`), from GCC's ELF
  files, and from YAFF's when the compiler is there;
- one run on dev-4, with a program that asks for more memory than there is and one that is damaged.

**Steps:** (1) the loader with its tests; (2) the start code's note and GCC's `hello`; (3) the switch, with our compiler;
(4) YAFF goes.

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
| Linker for GCC's programs | another build of GNU ld (its FDPIC target; not tried) |

The other way was r9 set once at the start, with function pointers as always: within 1 % of the size and less work, but with one table of
addresses for the whole program, so without libraries. The loader refuses OS/ABI 65 until that step is built.

**What comes with it:**
- **Constants with addresses in them** can't be shared: the addresses differ per copy. They stay in each copy's data, as in §4.
  Plain constants are shared. The compiler must know at each access whether a thing lies beside the code or in the data. For an
  `extern const` it can't, so it takes the address from the table, as GCC does: one more load.
- **A value on the border** between code and data must belong to one of them, so the two get a gap in the file's addresses.
- **Several copies at once:** the code needs a count of its users and goes when the last one ends. Two copies are the same program if
  they come from the same unchanged file. That is a question of rights, so it goes by the content's hash, not by name, place or time:
  otherwise one user's file becomes another's code.
- **The fix-up routine** no longer fits behind the code, which isn't written any more: it gets a place of its own.
- **The protection:** the code's region covers exactly this program's code, in PSRAM or flash; its grain is 32 bytes in both. The
  number of regions stays.

**Code in flash:**
- **A fixed place** in whole erase blocks of 4 KB, with a table of what lies where. Code that finds its data by r9 runs there
  unchanged; no address is written into flash.
- **Updates:** a program's blocks can't be erased while a copy of it runs. Either the update waits or refuses, or the new version
  goes to other blocks and the old ones are freed at the last end.
- **While flash is written** nothing can run from it. Core 1 is paused for that today, wherever its program lies, so nothing new
  is needed, but a program in flash can't be promised to go on.
- **The cache** (16 KB, for flash and PSRAM together) serves it like the firmware. A random read takes about as long from flash as from
  PSRAM since the fast flash mode (282 and 305 ns, measured on dev-4). It saves the code's PSRAM and the loading time, and is not
  expected to be faster.
- **Wear, room beside the firmware's two images, and what a secured board says to unsigned code in flash** need a design of
  their own.

**What §3 to §5 leave open for it:** the note's third word, the OS/ABI byte that is checked, and the parts with a base. PC-relative
files go on working beside it.

**Outside the loader, these places assume that code and data lie side by side in the program's arena.** They stay as they are now:

| Place | Assumes |
|---|---|
| `src/native/run_core1.c`, `run()` | the code's start is the arena's start, for the routine's description |
| `src/native/run_host.c`, `load_step()` | the same, for all it copies: code, data, routine, arguments |
| `src/native/run_host.c`, `native_row()` | a program's memory is from its code's start to its data's end |
| `src/core/core1_places.c`, `core1_place_part()` (test builds) | the code runs from the arena's start to the data |
| `src/native/box_check.h`, `box_mem_t` | says so in its comment; its code takes any two spans |

## 9. Sources

- ARM FDPIC ABI 1.0: github.com/mickael-guene/fdpic_doc, `abi.txt`.
- bFLT: Linux `include/linux/flat.h` and `fs/binfmt_flat.c`; github.com/uclinux-dev/elf2flt.
- Zephyr: `doc/services/llext`. Tock: `doc/compilation.md` of the Tock book, and libtock-c's `userland_generic.ld`.
- Relocations and the static base: Arm's "ELF for the Arm Architecture" (AAELF32) and AAPCS32.
