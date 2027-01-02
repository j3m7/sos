# sdk: writing programs in C for SOS

What it takes to write C programs for SOS and run them from its shell on a
Pico Plus 2 W, and to build the C compiler that runs on the board itself. The programs people use are in
[`apps/`](../apps/README.md): `cc`, the compiler's command, and Tetris. The design is
[docs/design/native.md](../docs/design/native.md), §12. The headers a program shares with the firmware are the
firmware's own, in `../src`. A firmware built with `SOS_FEATURE_NATIVE` runs them:
`native <file>`.

| | |
|---|---|
| `start/` | the startup code every program begins with; `note.c`, what a program says about itself; `memory.c`, what the compiler calls, for programs without the C library |
| `libc/` | the C library: musl's files in `musl/`, the layer over SOS's calls in `sos.c` and `musl/sos/`, the beginning of a program in `start.c`, the heap in `heap/` |
| `examples/` | small programs, the firmware's test files among them; in `examples/libc/`, with the library |
| `view/` | SOS's own full-screen list, pager and editor for a program: with a typed line and rows of its own. `libscreen.h` is what a program sees of it, as a shared library; mail and irc use it, and `tests/ui.c` is an example. `files.sh` says what such a program is built with |
| `tests/` | `programs.sh` builds the examples, `hostile/`, programs that try to get out, and `net/`, a download for a board (it and `hostile/bad_net.c` need the network); `libc.sh` tests the library, `self.sh` the compiler as a program: it makes itself, and its package; `screen.sh` the screen calls, `views.sh` the full-screen views; `self-board.py` the compiler making itself on a board, by hand; `ends-board.py` how programs end on a board, by hand; `two-board.py` two programs, and four, at once on a board, by hand; `kill-board.py` `kill` for scripts and a card job on a board, by hand; `compare-board.py` the programs of two compilers or two C libraries beside each other on a board, by hand, with `compare-kit.sh`, which builds them, and `compare-standin.sh`, which tries the script without a board; `hard-cases.py` the hardest cases for the compiler, over 500, each against what GCC and clang say, in the emulator and on a board, by hand |
| `tools/build-cc.sh` | downloads the pinned sources of our compiler and builds it for this PC; in `cc`'s source package it takes those there |
| `tools/cc.sh` | compiles a program for SOS; with `--libc`, with the library `tools/libc.sh` built |
| `tools/gcc.sh` | the same with GCC, without the C library: an ELF file ([docs/design/program-file.md](../docs/design/program-file.md)) |
| `tools/apart.py` | takes a program file apart and checks it, more strictly than the loader does |
| `tools/run.py` | runs a program on the PC, in an emulated processor |
| `tools/build-self.sh` | builds the compiler itself as a program for SOS, `out/cc`, and what goes with it on a card, `out/card` |
| `tools/libc-so.sh` | the C library as a shared one, `out/libc.so.1`, called by `tools/libc.sh`. `SOS_SHARED=1` makes `cc.sh` and `build-self.sh` use it ([design](../docs/design/shared-code.md)) |
| `tools/compress.sh` | compression for programs: zlib, as the shared library `out/libcompress.so.1` and as `out/libz.a`. Called by `tools/build-self.sh` |
| `tools/screen-so.sh` | the full-screen list, pager and editor as a shared library, `out/libscreen.so.1`, after `tools/libc.sh`; the package is [`apps/libscreen`](../apps/libscreen/README.md) |

    cd sdk
    tools/build-cc.sh ~/sos-cc
    tools/cc.sh ~/sos-cc examples/hello.c -o hello
    tools/apart.py hello

`tests/programs.sh ~/sos-cc` compiles every example and checks the files. `tests/libc.sh ~/sos-cc` compares the library's results with those of the PC's, in the emulator.

## The compiler

It is TinyCC with a code generator for the RP2350's Cortex-M33, https://github.com/j3m7/tinycc, branch `sos`; `tools/build-cc.sh` names the commit.
It reads standard C with GNU's extensions, as TinyCC does, and links static ELF programs that can lie anywhere in memory
([docs/design/program-file.md](../docs/design/program-file.md)). There is one level of optimisation. With `-O0` or `-g` every variable stays in memory; `-O0` also leaves a `for` loop's third expression in front of the body, as in the source.
What it hasn't, it refuses with a message:

- thread-local variables, atomic operations on 8 bytes, bit-fields of 64 bits in packed structures;
- in assembler `ldr r0, =x` and `adr`; functions marked `naked`;
- constructors and destructors with a priority;
- object files for another processor, or that pass floats in registers of the FPU (`-mfloat-abi=hard`).

Atomic operations (`<stdatomic.h>`) are plain loads and stores in programs for SOS: `-mplain-atomics`, which `cc` on a board and `tools/cc.sh`
turn on. A program's data is in PSRAM, where the processor's own `ldrex` and `strex` never succeed. The plain ones are right as long as a
program has one thread, no signal handlers and no memory that others write to. The compiler by itself links the real ones, for code whose
variables are in the chip's SRAM: `-mno-plain-atomics` on a board. GCC puts the real ones into the code; `tools/apart.py`, which
`tools/gcc.sh` runs, refuses a program that has any, unless told that they are meant (`-with-strex`).

### What is for this board only

**The rule:** what the toolchain (the compiler, its run time library, the C library, the SDK) does only because of this board or of SOS is
off in the compiler by itself, turned on by `cc` and the SDK's build lines, can be turned off in a build, and stands in cc's manual
([apps/cc/man/cc.txt](../apps/cc/man/cc.txt), "What is special here"): what, why, what it relies on, and how to turn it off. A test shows
that turning it off really does. Where no other form makes sense, the manual says so. The compiler is meant for code without SOS too, in the
chip's SRAM for instance, and what is right for a program in PSRAM can be wrong there without a message.

| | turned on by | turned off by | tested in |
|---|---|---|---|
| atomic operations by plain loads and stores | `-mplain-atomics` | `-mno-plain-atomics`; with `tools/cc.sh`, which links by hand, `thumb-libtcc1.a` among the arguments | `tests/libc.sh`, `tests/self.sh` |
| doubles by the RP2350's coprocessor | the start file | `-mno-dcp` | `tests/libc.sh`, `tests/self.sh` |
| code and data apart, by r9 | `SOS_CC_FORM`, as `tools/build-cc.sh` is run | `-mno-fdpic` for object files; `SOS_CC_FORM=one` for all | `tests/self.sh` |
| a C library for one thread | always | no other form | |

Constructors and destructors run in programs with the C library only (`tools/cc.sh` without `--libc` leaves them out).

A computed `goto` out of the scope of an array of variable length doesn't give the array's memory back before the function returns, as with GCC.

`tests/self.sh ~/sos-cc` lets the compiler, running in the emulator, make itself, and compares that with what the PC's compiler makes: the same, byte
for byte. The program is 0.41 MB in memory, and needs besides, in heap:

| | |
|---|---|
| a small program, compiled and linked | 0.6 MB |
| its own sources, compiled | 2.8 MB |
| itself, linked | 1.0 MB |

(MB: millions of bytes.) `native` gives a program 8 MB (2^23) at most.

### On a board

Install its package (../apps/README.md), or copy `out/card/var` of `tools/build-self.sh` to the card: `cc` to `/var/cc`, `include` to `/var/include`,
`lib` to `/var/lib`, `bin/cc` to `/var/bin/cc` (`chmod +x`). The firmware needs native programs. What you build yourself only runs if root has opened `/sys/bin/native` for you (`man native`).

    cp /var/cc/examples/hello.c .          # from its package: ~/apps/cc/examples, or /var/apps/cc/examples
    cc hello.c -o hello
    ./hello

`cc` asks for a heap of 1.5 MB (`-heap-size` when it is linked), about 2 MB in all. For a very large source file more
is needed: `native -m 4M /var/bin/cc ...`.

A program that says what heap it needs gets that and its code, data and stack, however small; one that doesn't gets a heap of 1 MB, and the rest on top:
`cc -heap-size=16384 hello.c -o hello`. Past that heap `malloc()` returns NULL, so leave some room.

A program's own stacks, for coroutines say, have to lie inside the stack it was given: take a larger `-stack-size`. Elsewhere, in the heap or among
the variables, it ends with "stack overflow".

The heap's memory is cleared as `malloc()` comes to it, 64 KB at a time: about 3 ms each, in the program's own time. One block of 1.9 MB took
70 ms (both with a debug build of SOS). To read past what `malloc()` or `sbrk()` gave, or behind the variables, ends the program. An allocator of your own gets all of its
memory cleared at once, in its `SOS_CALL_HEAP`, unless it asks with `SOS_HEAP_ASKS` as the library does (`libc/sos.c`).

SOS may keep a copy of a program's code in the board's flash, where anybody who has the board can read it, also if the card is encrypted.
`cc -private-code hello.c -o hello` marks a program whose code is never to be copied there. Say it where the program is linked; a shared
library is marked in the same way, by itself (`-shared -private-code`).

SOS runs a command line for a program (`SOS_CALL_RUN`, [docs/design/program-lines.md](../docs/design/program-lines.md)) only if the program was linked
with `cc -runs-lines`, and only while it has the full screen. Such a line can do nearly all that the user can do at the prompt. So no program whose work is to read
files or the network gets this mark here, and `pkg install` names each program in `bin/` that has it.

`+`, `-`, `*`, `/` and `sqrt()` of doubles use the chip's coprocessor when the firmware opens it to programs, and software otherwise, with the same
results to the last bit. The math functions are made of them; those for floats (`sinf`) are faster still, and `sqrtf()` is one
instruction of the processor.

Make few calls to SOS, and keep the code between them small. After a call, the program's code usually has to be fetched from PSRAM or flash
again: on a Pico Plus 2 W, work with 15 KB of code took 0.09 ms on its own, 0.5 ms after an `fstat()` and 1 ms after a `read()` of 4 KB.

The C library is musl, without threads, wide-character streams, networks, processes and locales other than "C". What differs from Linux:

- A file opened by `sos_call(SOS_CALL_OPEN, ...)` with `SOS_O_UNFINISHED` goes when the program ends, however that is, unless it was renamed or kept first (`src/files/openfiles_abi.h`).
- A program that fails with half its output written says so by `sos_call(SOS_CALL_OUTPUT_CUT, 0, 0, 0, 0)` before it ends with a status other than 0: the next command of the line then gets a read error in place of an end, and a file is said to be incomplete. Without it a status such as `grep`'s 1 tells them nothing.
- `SOS_CALL_UNLINK_IF` removes a file only if it is still the one that a `stat()` or `fstat()` gave, and with `sos_file_same_t` only if nobody has written to it since.
- A directory that a shell or a script works in can't be removed or moved: `EBUSY`.
- `tmpfile()` and `tmpnam()` use `/var/tmp/<uid>`, as there is no `/tmp`. What a program stopped by Ctrl-C leaves there goes when the card is mounted, 16 files each time. Without `$HOME` both fail.
- SOS opens no file twice while it is being written: the second `open()` fails with `EBUSY`. `freopen()` of a stream's own file works, as the stream closes it first; when it then can't be opened, the file is closed all the same.
- A program may have 64 files open, though SOS gives it six: those only read are closed and opened again as needed. When their directory gets another name meanwhile, they aren't found any more.
- `clock()` begins again after 35.8 minutes of a run, as its microseconds have 32 bits.
- `time_t` and `off_t` have 64 bits: objects and libraries made with the library before have to be compiled again.
- A function of your own with external linkage called `memcpy`, `memset`, `memchr` or `strnlen` takes the place of the library's in `printf()` too.

#### The compiler makes itself on a board

`cc`'s source package has the directory `board` for that, with a Makefile ([apps/cc/README.md](../apps/cc/README.md)).

Licences: LICENCES.md.
