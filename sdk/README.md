# sdk: writing programs in C for SOS

What it takes to write C programs for SOS and run them from its shell on a
Pico Plus 2 W, and to build the C compiler that runs on the board itself. The programs people use are in
[`apps/`](../apps/README.md): `cc`, the compiler's command, and Tetris. The design is
[docs/design/native.md](../docs/design/native.md), §12. The headers a program shares with the firmware are the
firmware's own, in `../src`. A firmware built with `SOS_FEATURE_NATIVE` runs them:
`native <file>`.

| | |
|---|---|
| `self/` | the Makefile with which the compiler compiles itself on a board |
| `start/` | the startup code every program begins with; `note.c`, what an ELF program says about itself |
| `libc/` | the C library: files from yasos_libc in `yasos/`, the math functions from musl in `musl/`, the layer over SOS's calls in `sos.c` |
| `patches/` | changes to the compiler, put in when it is built |
| `examples/` | small programs, the firmware's test files among them; in `examples/libc/`, with the library |
| `view/` | SOS's own full-screen list, pager and editor for a program: `view.h` says how, `tests/views.c` is an example |
| `tests/` | `programs.sh` builds the examples, `hostile/`, programs that try to get out, and `net/`, a download for a board (it and `hostile/bad_net.c` need the network and an image with the test commands); `libc.sh` tests the library, `names.sh`, `registers.sh`, `flags.sh` and `many.sh` what `patches/` changes in the compiler, `lost.py` looks for one of its mistakes in any program, `screen.sh` the screen calls, `views.sh` the full-screen views, `self.sh` the compiler compiling itself; `card-source.sh` its package made from the directory for a board; `self-ref.sh` and `self-board.py` the same on a board; `ends-board.py` how programs end on a board, by hand; `two-board.py` two programs, and four, at once on a board, by hand; `kill-board.py` `kill` for scripts and a card job on a board, by hand |
| `tools/build-tcc.sh` | downloads the pinned compiler and builds it for this PC; in `cc`'s source package it takes the copy there |
| `tools/cc.sh` | compiles a program with the options SOS needs; with `--libc`, with the library `tools/libc.sh` built |
| `tools/gcc.sh` | the same with GCC, without the C library: an ELF file ([docs/design/program-file.md](../docs/design/program-file.md)) |
| `tools/apart.py` | takes a program file apart and checks it by the rules of the loader (not an ELF file: `readelf` does) |
| `tools/run.py` | runs a program on the PC, in an emulated processor |
| `tools/build-self.sh` | builds the compiler itself as a program for SOS: `out/tcc`, and `out/cc` with the front end |
| `tools/card.sh` | puts what a board's card needs for it into `out/card` |
| `tools/card-source.sh` | puts what a board makes the package `cc` from into `out/card/board` |
| `tools/root.sh` | puts the files that compiler needs into `out/root`, as they would lie on the card |

    cd sdk
    tools/build-tcc.sh ~/sos-tcc
    tools/cc.sh ~/sos-tcc -O2 examples/hello.c -o hello
    tools/apart.py hello

`tests/programs.sh ~/sos-tcc` compiles every example and checks the files. `tests/libc.sh ~/sos-tcc` compares the library's results with those of the PC's, in the emulator.

## The compiler as a program

`tests/self.sh ~/sos-tcc` lets the compiler, running in the emulator, compile and link its own
sources, and compares all of it with what the PC's compiler makes. It is the same, byte for byte. On a
board it has done the same ("The compiler compiles itself on a board", below). The program is 2.5 MB. The memory it
needs with all of its own:

| | |
|---|---|
| a program of 100 lines, `-O0` / `-O2` | 2.7 / 2.8 MB |
| a program of 1,000 lines, `-O0` / `-O2` | 2.8 / 3.4 MB |
| linking those | 2.7 MB |
| its own sources, the largest file | 6.9 MB |
| linking itself, with `-Wl,--gc-sections` | 5.4 MB |

(MB: millions of bytes.) `native` gives a program 8 MB (2^23) at most. Linking itself without that option needs about all of it, and may fail.

### On a board

`tools/card.sh ~/sos-tcc` makes `out/card/var`; its `cc` goes to `/var/cc` on the card and `bin/cc` to `/var/bin/cc`
(`chmod +x`). Or install its package, which has all of that in `apps/cc` (../apps/README.md). The firmware needs native programs, and root has to open `/sys/bin/native` for the user (`man native`).

    cp /var/cc/examples/hello.c .          # from its package: ~/apps/cc/examples, or /var/apps/cc/examples
    cc hello.c -o hello
    ./hello

`cc` asks for a heap of 2 MB (`-heap-size` when it is linked), about 4.6 MB in all. For a very large source file more
is needed: `native -m 7M /var/bin/cc ...`. Firmware that doesn't know that wish yet gives a program started by its
name 2 MB, too little for the compiler; there it is `native -m 4M /var/bin/cc hello.c -o hello`.

A program that says what heap it needs gets that and its code, data and stack, however small; one that doesn't gets 2 MB:
`cc -heap-size=16384 hello.c -o hello`. Past that heap `malloc()` returns NULL, so leave some room.

The math functions work out doubles in software; those for floats (`sinf`, `sqrtf`) are faster.
`printf` has no `%a`: it takes the argument and prints `%a` as it stands. It would add 1.2 KB to every program that prints.

#### The compiler compiles itself on a board

On a Pico Plus 2 W, 2026-12-25: all 77 of its files and the linked program were the same, byte for byte, as the PC's.
The compiler made on the board then compiled two of those files and `hello.c` there, all of them right.

| | |
|---|---|
| the 77 files | 101 minutes |
| the slowest one, `source/unity/ir.c` | 10.5 minutes |
| linking | 38 s |

Everything ran with `native -m 7600K`: 8 MB aren't free in one piece. `tests/self-ref.sh ~/sos-tcc` makes the PC's
files and what the board needs, `tests/self-board.py` runs the board (by hand only; its head has the steps).
**As a package, with `pkg build`:** `tools/card-source.sh` makes the directory `board` of `cc`'s source package, with the
installed `cc` as the compiler ([apps/cc/README.md](../apps/cc/README.md)). `tests/card-source.sh` checks on the PC that it
gives the package's `cc`; with `ALL=1` the emulator compiles every file.
`self/Makefile` is the same build for SOS's `make` ('man make'), with one list of options for all files; `self-ref.sh`
checks that it gives the same files on the PC. The
compiler needs its library `libtcc1.a` (the PC's: `armv8m-libtcc1.a`) when it only compiles, too: without it the PC's
compiler makes other code, and says nothing.

## What to watch out for

- **No global variable or function may be called `end`** (nor `_end`, `__end__` and the like): this version
  of the compiler gives it the linker's address for the end of the program. SOS refuses such a file as
  damaged. To be fixed in the compiler.
- Constants aligned to more than 8 bytes may not be, and a pointer to before the first object of the data
  becomes one into the code.
- `alloca/VLA: no register is free to move the stack top`: a function with an array of variable length, or
  `alloca()`, that has more values in use at that point than there are registers. The compiler stops there,
  where it used to make a program that lost one of them. None of the compiler's own 1,200 test programs gets
  it. The way around: take the array in a function of its own, or give it a fixed length.

Licences: LICENCES.md.
