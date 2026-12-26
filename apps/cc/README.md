# cc: a C compiler that runs on the board

TinyCC, with a C library for SOS and a front end (`cc.c`) that adds the options every program for SOS needs. On a Pico
Plus 2 W whose firmware has native programs; root has to open `/sys/bin/native` for the user (`man native`).

```
cc hello.c -o hello
./hello
```

`examples/` has a few programs to try. What the compiler can do, and the memory it takes, is in
`sdk/README.md`.

## Building it

On a Linux PC with gcc, make and git, from the top of the repository or of cc's source package:

```
sdk/tools/build-tcc.sh ../tcc       # the compiler for this PC, in a new directory
sdk/tools/libc.sh ../tcc            # the C library
sdk/tools/build-self.sh ../tcc      # the compiler for SOS: sdk/out/cc
sdk/tools/card.sh ../tcc            # what it needs beside it on the card: sdk/out/card/var/cc
```

The repository downloads TinyCC in the first step. The source package has it, with the changes of `sdk/patches` already in
it, in `sdk/tinycc`, and downloads nothing.

The licences are in `sdk/LICENCES.md`.
