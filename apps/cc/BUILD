@SELF@: everything `cc` is built from

    apps/cc/       the command, in front of the compiler
    sdk/           the C library, the startup code and the build's scripts (sdk/README.md)
    sdk/tinycc/    TinyCC, with the changes of sdk/patches already in it
    src/           the headers shared with SOS

On a Linux PC with gcc, make and git, in this directory. Nothing is downloaded.

    sdk/tools/build-tcc.sh ../tcc       # the compiler for this PC, in a new directory
    sdk/tools/libc.sh ../tcc            # the C library
    sdk/tools/build-self.sh ../tcc      # the compiler for SOS: sdk/out/cc
    sdk/tools/card.sh ../tcc            # what it needs beside it on the card: sdk/out/card/var/cc

`cc` looks for the last one's files in /var/cc: sdk/README.md, "The compiler as a program", says how both go on a card.

The licences are in LICENSE and sdk/LICENCES.md.
