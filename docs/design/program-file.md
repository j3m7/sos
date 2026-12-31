# The file of a native program: ELF

Status (2026-12-30): **proposed, nothing built.** The user's decisions so far: a standard format and none of our own; plain ELF
first; sharing a program's code and running it from flash are the next step after it (§8). It replaces YAFF ([native.md](native.md)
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
| `PT_LOAD` | in ascending order, not overlapping: first those that aren't writable (code, constants, relocations), then the writable ones. At least one of each, and none both writable and executable |
| Alignment | `p_align` a power of two up to 4096. Writable data starts in an MPU grain (32 bytes) that holds nothing of the part before it |
| `PT_DYNAMIC` | `DT_REL`, `DT_RELSZ`, `DT_RELENT` = 8; other entries are ignored, except those refused below |
| Relocations | `R_ARM_RELATIVE` only, in writable data, at any address: a packed structure's pointer isn't on a word |
| `PT_GNU_STACK` | its size is the stack (`-z stack-size`); 0 or no header: 32 KB; 4 KB at least |
| `PT_NOTE` | ours, below. Other notes are ignored |

**Our note**, 28 bytes: name `SOS`, type 1, three words:
1. the version of the calls ([native.md](native.md) §5), now 1;
2. the heap the program wants in bytes, 0 for no wish;
3. how it finds its data: 0, relative to PC. The loader refuses any other value, so §8 can add one.

It comes from the start code, not from the compiler: the version belongs to the headers a program was built with. A file without
it is refused as "not built for SOS". A static Linux program would otherwise start, and fault.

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
- **`.bss`** is what a segment's memory has beyond its file part. Core 1 clears the whole data region before the program is loaded.
- **GNU ld's own page of 64 KB** would leave a hole of up to that size, so such a file is refused with the option to use.

## 5. Who does what

**Privileged, core 0**, from the first 308 bytes of the file and the note:
- one pure function says what goes where, or why not. All sums are in 64 bits, as today; it reads no relocation and no
  dynamic section;
- it gives **two pieces, code and data, with their relation stated** (now always "one base"), so that §8 adds a relation and
  changes none of what lies around it.

**In the box, unprivileged:** the fix-up routine reads the dynamic section and the relocations where they were loaded. For each it
checks the kind and that the place lies in writable data, and adds the base to the word there. The word itself isn't checked: a
wrong one hurts this program only, like a wrong pointer of its own. A damaged table ends as "damaged", or as a fault of the
program.

**A program starts** with argc, argv and the environment in r0 to r2, as now. r9 holds nothing.

**Both formats side by side** until the switch: the magic number chooses. Starting by name (`BYNAME_NATIVE_MAGIC`) gets the
second one.

## 6. Programs made by GCC

Options alone, tried with a small file and GCC 16.2; the result was read with `readelf`, not run:

```
arm-none-eabi-gcc -mcpu=cortex-m33 -mthumb -mfloat-abi=softfp -mfpu=fpv5-sp-d16 -O2 -fPIE -fvisibility=hidden -nostdlib \
  -Wl,-pie,--no-dynamic-linker,-z,text,-z,noseparate-code,-z,noexecstack \
  -Wl,-z,max-page-size=32,-z,common-page-size=32,-z,stack-size=32768 start.c hello.c
```

- `-z text` makes the linker refuse what would need patched code.
- A linker script with `PHDRS` loses the stack size, so none is used.
- newlib isn't built this way; our C library is, once compiled with these options.

A `hello` built like this is the test input until our compiler writes files, and runs in the emulator (`tests/qemu`).

## 7. Cost and tests

- **Only builds with native programs** pay: the Plus 2 W by default. The Pico 2 W's image doesn't change.
- **YAFF's loader today:** 1,520 bytes of layout and 216 of fix-up routine (-Os), and both fall away at the switch. ELF's is
  estimated at about the same. No static RAM. Measured when built.
- **In a program's memory:** its relocations stay, 8 bytes each. The compiler, the largest, has about 900.

**Tests:**
- the layout and the routine on the PC, with files by GCC and by hand: each refusal, each number at its limits, cut-off files,
  one or several segments, unaligned places;
- two fuzz targets: header and note with the layout; the dynamic section and relocations with the routine, over memory of
  exactly the size it was told;
- the hostile programs of the box (`sdk/tests/hostile`) in both formats;
- `hello` in the emulator; one run on dev-4, with a program that asks for more memory than there is and one that is damaged.

**Steps:** (1) the loader with its tests; (2) the start code's note and GCC's `hello`; (3) the switch, with our compiler;
(4) YAFF goes.

## 8. The next step: shared code, and code in flash

Both ask for the same thing: code and data that lie anywhere, each on its own. Then two copies of a program use one copy of the code,
and the code may stay in flash while the data is in PSRAM. Relative to PC that can't be. Two ways, **compared, not decided**:

| | (a) FDPIC, as its ABI says | (b) r9 as data base, function pointers as always |
|---|---|---|
| Standard | an ABI of its own, OS/ABI 65; made for shared libraries | plain ELF and AAPCS's "static base"; that the parts may lie apart is our note's third word |
| Size against PC-relative | +4 to 5 % code, and 8 bytes per descriptor | within 1 % |
| r9 | set by the caller for each call through a pointer, restored after calls | set once at the start, never changed |
| Function pointers | descriptors, so the start, `qsort`, `atexit` and signals follow | plain addresses |
| The generator (TinyCC) | data by r9, descriptors, r9 saved and restored, four new relocations | data by r9 |
| The file | `R_ARM_RELATIVE`, `R_ARM_FUNCDESC_VALUE`, or the list `.rofixup`; a load map in r7 | `R_ARM_RELATIVE` only |
| The loader | two bases; descriptors, or the map and the program's own start code | two bases: which one a word gets follows from the segment its value lies in |
| Linker for GCC's programs | another build of GNU ld (its FDPIC target; not tried) | ours links it, tried; r9's value isn't in the file, so the table of addresses goes first in the data by a linker script |
| Shared libraries later | yes | no |

r9 is constant in (b) because a program without shared libraries has one table of addresses only. Descriptors carry r9 from one library to
another; without libraries they carry the same value each time.

**For both:**
- **Constants with addresses in them** can't be shared: the addresses differ per copy. They stay in each copy's data, as in §4.
  Plain constants are shared. The compiler must know at each access whether a thing lies beside the code or in the data. For an
  `extern const` it can't, so it takes the address from the table, as GCC does: one more load.
- **A value on the border** between code and data must belong to one of them, so the two get a gap in the file's addresses.
- **Several copies at once:** the code needs a count of its users and goes when the last one ends. Two copies are the same program if
  they come from the same unchanged file; that needs a rule (its content's hash, or its place and version on the card).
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

**What §3 to §5 leave open for it:** the note's third word, the OS/ABI byte that is checked, and the two pieces with a stated relation. PC-relative
files go on working beside either.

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
