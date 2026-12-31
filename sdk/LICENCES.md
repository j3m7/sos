# Licences

Our own code here is under the GNU General Public License, version 3 or later, as SOS is (../LICENSE).

## Files taken over from others

`libc/musl/`, the C library, is from musl (https://musl.libc.org), commit 35ae119d (2026-12-21): MIT, with parts by Sun
Microsystems, David Schultz, Stephen L. Moshier, Arm and others under licences like it, as each file and
`libc/musl/COPYRIGHT` say. The files are unchanged, with two exceptions in `include/`: `limits.h` has SOS's `PATH_MAX`,
and `bits/alltypes.h` is what musl's own build makes of its lists for ARM. Two folders are ours: `private/`, small stand-ins
for musl's internal headers, where SOS has no threads and no kernel (`atomic.h`, `libc.h`, `locale_impl.h` and
`stdio_impl.h` have lines of musl's), and `sos/`, what musl's stdio asks of the kernel. Left out: threads, wide-character
streams, networks, processes, time zones and `setlocale()`; in place of the last two are `libc/zone.c` and
`libc/locale.c`, which are ours.

`libc/heap/` is from https://github.com/matgla/yasos_libc, commit 7b5cd5f13995b43a1d3fb2d7d4a1c1f28991e07c (2026-11-25), by
Mateusz Stadnik, under the MIT licence each file has at its top: `malloc.c`, where `realloc()` was changed to grow a block at
the heap's end, and `aeabi_mem.c`. The code of `libc/setjmp.S` is ours.

Not in this repository, but fetched by `tools/build-tcc.sh` from https://github.com/j3m7/tinycc: the TinyCC fork
https://github.com/matgla/tinycc, commit c79fd485c2daab3c70707d5b20f49447d809d3e0, GNU Lesser General
Public License 2.1. A program that uses doubles, or divides 64-bit numbers, has parts of its runtime library in it.
`tools/build-tcc.sh` puts in the changes in `patches/`, under the same licence. `tools/build-self.sh` changes a copy
of the compiler's sources in two more places before it builds them (the script says which): whoever passes on
`out/tcc` or `out/cc` has to pass on those sources and these changes as well. In `cc-<version>-source.tgz` the sources are
twice: in `sdk/tinycc` with the changes in `patches/`, and in `board`, what a board compiles, with those two as well; each
of the two files says so in its first line.

The packages `cc`, `tetris`, `mail` and `irc` (../apps/README.md) have theirs in the repository they come from, beside them: all of this
in `cc-<version>-source.tgz`, Tetris in `tetris-<version>-source.tgz` and mail in
`mail-<version>-source.tgz` and irc in `irc-<version>-source.tgz`, whose `README.md` says which of the former it goes with.
