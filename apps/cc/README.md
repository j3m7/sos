# cc: a C compiler that runs on the board

TinyCC, with a C library for SOS and a front end (`cc.c`) that adds the options every program for SOS needs. On a Pico
Plus 2 W whose firmware has native programs; root has to open `/sys/bin/native` for the user (`man native`).

```
cc hello.c -o hello
./hello
```

`examples/` has a few programs to try. What the compiler can do, and the memory it takes, is in
`sdk/README.md`.

## Building it on the board

The compiler compiles itself, with `pkg build`. Its source package, `cc-<version>-source.tgz`, has a directory for that,
`board`. As a user who may run native programs, not as root, with the package `cc` of the same version installed for
everyone and the clock set:

```
tar xf cc-<version>-source.tgz
pkg build cc-<version>-source/board
sha256sum /var/bin/cc cc-<version>-source/board/cc
```

It takes nearly two hours and most of the PSRAM: nothing else large can run meanwhile. The new `cc` is the same as the
package's, byte for byte. With a `cc` of another version it isn't: that one puts its own headers and library into it.

`cc-<version>.tgz` is then in the working directory. `pkg install --unsigned ./cc-<version>.tgz` installs it for you
alone; for everyone, root does that, with the file's whole path. `-f` goes before `--unsigned` when that version is
installed there already.

**When it was stopped,** the same `pkg build` line goes on with the file it was at. After a reset or a power cut the last
file made may be only half there, and `make` can't know. In `board`, `make -n cc` shows what is still to be made: remove
the `.o` that comes just before the first one shown, in the order of `OBJS` in the `Makefile`. If it shows nothing or only the
last command, which makes `cc`, remove the last `.o` of `OBJS`. A `cc-<version>.tgz.part` in the working directory has to go too.

**If `cc` is only in your own `~/bin`,** build with its path first; `pkg build` then has only to pack:

```
cd cc-<version>-source/board
make CC="native -m 7600K /home/<you>/bin/cc" cc
cd ../..
pkg build cc-<version>-source/board
```

The libraries in `board/lib` are not compiled there: they come from the PC's build, below.

## Building it on a PC

On a Linux PC with gcc, make and git, from the top of the repository or of cc's source package:

```
sdk/tools/build-tcc.sh ../tcc       # the compiler for this PC, in a new directory
sdk/tools/libc.sh ../tcc            # the C library
sdk/tools/build-self.sh ../tcc      # the compiler for SOS: sdk/out/cc
sdk/tools/card.sh ../tcc            # what it needs beside it on the card: sdk/out/card/var/cc
sdk/tools/card-source.sh ../tcc     # what a board makes it from: sdk/out/card/board
```

The repository downloads TinyCC in the first step. The source package has it, with the changes of `sdk/patches` already in
it, in `sdk/tinycc`, and downloads nothing.

The licences are in `sdk/LICENCES.md`.
