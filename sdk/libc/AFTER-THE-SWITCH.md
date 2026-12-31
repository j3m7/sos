# To do when this branch is merged

For whoever merges `musl-stdio` once the switch to our own compiler is in main. Delete this file in the merge.

1. `sos.c`, `_start()`: conflicts with the switch's constructors and destructors (`begin_all()`, `end_all()`, `SOS_ELF`). Keep them,
   and this branch's `exit()`. `end_all()` is given to `atexit()` first, so it runs last: musl's `atexit()` calls in reverse order too.
2. `math_signs.c`, and `ldexpl()` in `math_small.c` and `math.h`: drop them, musl has these functions. Take this branch's `assert.c`;
   the switch's `yasos/assert.c` goes with the folder.
3. `tools/{libc,cc,root,card,build-self}.sh`, `apps/tests/make.sh`, and `tests/{flags,many}.sh` if they are still there: both branches change
   them. Of this one: the headers are `libc/include` and `libc/musl/include`; the sources are in `libc/`, `libc/heap/`, `libc/musl/`
   and its folders; `src/time/` is compiled with `-Dsnprintf=__zone_no_text`.
4. `tests/card-source.sh` fails here with the old compiler, which doesn't build itself with musl's headers (`offsetof` is defined twice).
   It has to pass with ours.
5. `time_t` and `off_t` have 64 bits: `libc.a`, `sos.o` and every program are built anew, together, and so are the packages.
6. Search for `yasos` in `sdk/`, `apps/`, `docs/` and `THIRD_PARTY.md`: what the switch adds may name the old folder.
7. All of `just test-sdk` with our compiler, the library's tests with GCC as well.
8. A run on dev-4, which this branch never had: `tests/libc/`'s programs (`ends.c` with a file `full` that is an ordinary one), Tetris, irc,
   mail. What the emulator can't show: `tmpfile()`, whose file SOS removes only once it is closed; Ctrl-C with output still in a buffer; a
   card that is really full; `localtime()` in the board's zone.

Known limits: `freopen()` with the path of a file that the stream itself has open for writing should fail with EBUSY, since musl opens
the new file before it closes the old one and SOS refuses that. Only a change of musl's `freopen.c` would help. A program with a global
function of its own named `memcpy`, `memset`, `memchr` or `strnlen` breaks `printf()`, as with musl on Linux.
