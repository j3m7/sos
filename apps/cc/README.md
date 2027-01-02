# cc: a C compiler that runs on the board

TinyCC with a code generator for this processor, a C library for SOS and a front end (`cc.c`) that tells it where its files are. On a Pico
Plus 2 W whose firmware has native programs; everybody may start it if root installed it, but root has to open `/sys/bin/native` for a user to start what it makes (`man native`).

```
cc hello.c -o hello
./hello
```

`cc` looks for its own files in the directory it lies in, then in `apps/cc` beside its `bin`, then in `/var/cc`. Headers and what `-l` reads
come with the packages of the libraries, in `/var/include` and `/var/lib`: the C library's with `libc`, without which nothing compiles.

Programs share the C library, `/var/lib/libc.so.1` from the package `libc`, and so does `cc`. `cc.static` is the same compiler with the
library in it, as are the programs it makes: for repairs, when that file is missing or damaged (`man cc`). `cc -static` puts the library
into one program.

`-lz` is zlib, from the package [`libcompress`](../libcompress/README.md), which has to be there to make such a program and to run it. With `-static` it isn't needed.

The options are TinyCC's: `cc -h` and `cc -hh` list them. `cc -ar rcs libx.a a.o b.o` makes a library, and `cc -ar r libx.a b.o` puts a new
`b.o` into it.

**Copies of a program share its code** in memory when its file can be changed by nobody but root (`man progmem`). `cc` makes every
program so that this works, with code and data apart; there is no option to give. `-mno-fdpic` makes object files for programs in
one part, which never share. On a board `cc` can't link such a program, as the C library there is for the other form; on a PC,
`SOS_CC_FORM=one` with `sdk/tools/build-cc.sh` makes a compiler and a library for them. The two can't be mixed: object files and
libraries made with `-mno-fdpic`, or by a `cc` that didn't know the form yet, are refused with `the object file was made without
-mfdpic`. Make them again, with `make -B` where there is a Makefile, as `make` doesn't look at which compiler made a file. A
program built so needs firmware that knows the form; an older one says `the program isn't built for SOS`.

**Atomic operations** (`<stdatomic.h>`) work, by plain loads and stores: a program here has one thread, and nobody else writes to its
memory. `-mno-plain-atomics` links the processor's own instead. They succeed only in the chip's SRAM, and a program's data is in
PSRAM: here such a program hangs.

`examples/` has a few programs to try. What the compiler can do, and the memory it takes, is in
`sdk/README.md`.

## Building it on the board

The compiler compiles itself, with `make`. Its source package, `cc-<version>-source.tgz`, has a directory for that,
`board`. As a user who may run native programs, not as root, with the package `cc` of the same version installed for
everyone and the clock set:

```
tar xf cc-<version>-source.tgz
cd cc-<version>-source/board
make cc cc.static
cd ../..
pkg pack cc-<version>-source/board
sha256sum /var/bin/cc /var/bin/cc.static cc-<version>-source/board/cc cc-<version>-source/board/cc.static
```

Two files are compiled, and linked twice; the large one is the compiler, and takes nearly all of the time and 3 MB of the PSRAM. The new `cc` is the
same as the package's, byte for byte. With a `cc` of another version it isn't: that one puts its own headers and library into it.

`cc-<version>.tgz` is then in the working directory. `pkg install --unsigned ./cc-<version>.tgz` installs it for you
alone; for everyone, root does that, with the file's whole path. `-f` goes before `--unsigned` when that version is
installed there already.

**When it was stopped,** the same `make` line goes on. After a reset or a power cut the last file made may be only half there, and
`make` can't know: remove `cc.o`, `tcc.o`, `cc` and `cc.static` from `board`, and a `cc-<version>.tgz.part` in the working directory.

**If `cc` is only in your own `~/bin`,** build with its path:

```
cd cc-<version>-source/board
make CC="native -m 4M /home/<you>/bin/cc" cc cc.static
cd ../..
pkg pack cc-<version>-source/board
```

The libraries in `board/lib` are not compiled there: they come from the PC's build, below.

## Building it on a PC

On a Linux PC with gcc, make and git, from the top of the repository or of cc's source package:

```
sdk/tools/build-cc.sh ../sos-cc     # the compiler for this PC, in a new directory
sdk/tools/libc.sh ../sos-cc         # the C library
sdk/tools/build-self.sh ../sos-cc   # the compiler for SOS: sdk/out/cc, and in sdk/out/card what it needs beside it on the card
                                    # (var/cc) and what a board makes it from (board)
```

The repository downloads the compiler's sources (https://github.com/j3m7/tinycc) in the first step. The source package has them in
`sdk/tinycc` and downloads nothing.

The licences are in `sdk/LICENCES.md`.
