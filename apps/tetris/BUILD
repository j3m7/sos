@SELF@: Tetris

On a board where the package `cc` is installed (a Pico Plus 2 W), in this directory:

    make
    ./tetris

On a Linux PC: unpack @WITH@.tgz too, which has the compiler, and make that as its BUILD says, up to
the C library. Then, with this directory moved to apps/tetris in there, from the top of @WITH@:

    sdk/tools/cc.sh ../tcc --libc -O2 apps/tetris/rules.c apps/tetris/tetris.c -o sdk/out/tetris

The package's own program was made that way. The C library and the parts of the compiler's runtime that are in it have
their source in @WITH@.tgz, published beside this one.

The licences are in LICENSE here, and for the library in sdk/LICENCES.md there.
