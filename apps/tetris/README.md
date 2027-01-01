# tetris: Tetris, in C

Full screen, on a Pico Plus 2 W whose firmware has native programs and the screen calls (`screen.h`).

| Key | |
|---|---|
| left, right | move |
| up, `x`; `z` | turn; turn the other way |
| down | faster |
| space | drop |
| `p` | pause |
| `r` | again, after the end |
| `q`, Ctrl-C | quit |

## Building it on the board

With the package `cc` installed, in this directory:

```
make
./tetris
```

It takes about 20 seconds; after a change `make` compiles only what the change touches (`man make`).

## Building it on a Linux PC

This is how the package's own program is made: with the compiler and the C library built as cc's README (`apps/cc/README.md`)
says (its first two steps), from the top of the repository or of cc's source package:

```
sdk/tools/cc.sh ../sos-cc --libc -O2 -heap-size=16384 apps/tetris/rules.c apps/tetris/tetris.c -o sdk/out/tetris
```

`-heap-size` says how much heap the game needs, so that the board gives it 112 KB in all and not the 1 MB and more of a program
that doesn't say (`man native`).

Tetris's source package has only this directory: move it to `apps/tetris` in cc's, `cc-<version>-source`. The C library and
the parts of the compiler's runtime that are in the program have their source there, and their licences in
`sdk/LICENCES.md`. Tetris's own is the GNU GPL, version 3 or later.

`tests/test.sh ../sos-cc`, once it is there, tests the rules and plays a game in an emulator.
