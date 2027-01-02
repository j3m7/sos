# Licences

Our own code here is under the GNU General Public License, version 3 or later, as SOS is (../LICENSE).

## Files taken over from others

zlib (https://github.com/madler/zlib), by Jean-loup Gailly and Mark Adler, under the zlib licence (`LICENCE.zlib`), is in `libcompress.so.1`, in `libz.a` and in every
program made with `cc -static -lz`. `tools/compress.sh` compiles it, unchanged, from the commit in `../lib/zlib`; `cc-<version>-source.tgz` has those files in `sdk/zlib`.

wolfSSL (https://github.com/wolfSSL/wolfssl), by wolfSSL Inc., under the GNU General Public License, version 3 or later (`LICENCE.wolfssl`): eight files of its wolfCrypt are in
`pkg`. `../apps/base/pkg/build.sh` compiles them, unchanged, from the commit in `../lib/wolfssl`; `base-<version>-source.tgz` has them in `wolfcrypt`.

`libc/musl/`, the C library, is from musl (https://musl.libc.org), commit 35ae119d (2026-12-21): MIT, with parts by Sun
Microsystems, David Schultz, Stephen L. Moshier, Arm and others under licences like it, as each file and
`libc/musl/COPYRIGHT` say. The files are unchanged, with two exceptions in `include/`: `limits.h` has SOS's `PATH_MAX`,
and `bits/alltypes.h` is what musl's own build makes of its lists for ARM. (`tools/libc.sh` compiles `sqrt.c` with another name for its function, which `libc/sqrt.S` calls.) Two folders are ours: `private/`, small stand-ins
for musl's internal headers, where SOS has no threads and no kernel (`atomic.h`, `libc.h`, `locale_impl.h` and
`stdio_impl.h` have lines of musl's), and `sos/`, what musl's stdio asks of the kernel, with `tmpfile()` and `tmpnam()`. Left out: threads, wide-character
streams, networks, processes, time zones and `setlocale()`; in place of the last two are `libc/zone.c` and
`libc/locale.c`, which are ours.

The heap, `libc/heap/heap.c`, is ours, by the method of TLSF (M. Masmano, I. Ripoll, A. Crespo and J. Real, 2004) but with no code of
others. The code of `libc/setjmp.S`, `libc/aeabi.S`, `libc/mem*.S` and `libc/str*.S` is ours too. (Packages that have a file `LICENCE.yasos_libc` were made when one
file of the library was from https://github.com/matgla/yasos_libc, under the MIT licence.)
So is that of `libc/sqrt.S`, but for its sequence of instructions for the coprocessor, which is the Raspberry Pi Pico SDK's: BSD-3-Clause, with the text in that file.

Not in this repository, but fetched by `tools/build-cc.sh` from https://github.com/j3m7/tinycc (the commit is in that script): our compiler, TinyCC
(https://repo.or.cz/tinycc.git) with a code generator for this processor, GNU Lesser General Public License 2.1. A program that uses doubles, or
divides 64-bit numbers, has parts of its run time library in it; ours, `lib/thumb*`, may be copied and used in any way as long as their notice stays ("Copyright (c) 2026 Julio Martinez. Copying and distribution of this file, with or without modification, are permitted in any medium without royalty provided the copyright notice and this notice are preserved. This file is offered as-is, without any warranty."); `stdatomic.c` and `builtin.c` are TinyCC's. Two of ours, `lib/thumb-dcp.S` and `lib/thumb-ddiv.S`, for sums, products and quotients of doubles, have sequences of
instructions from the Raspberry Pi Pico SDK (https://github.com/raspberrypi/pico-sdk, BSD-3-Clause, Copyright (c) 2020 Raspberry Pi (Trading) Ltd.), and
its text has to go with every program that has that code: it is in each package as `LICENCE.pico-sdk`. Whoever passes on `out/cc` has to
pass on those sources as well: `cc-<version>-source.tgz` has them in `sdk/tinycc`, and those a board compiles in `board/tinycc`, unchanged.

`tests/hard-cases.py` also compiles that repository's tests, TinyCC's among them, from the sources fetched there. None of them is copied into
this repository: `tests/hard/expected.json` has only what they print.

Programs and packages of before 2026-12-30 were made by another compiler, the TinyCC fork https://github.com/matgla/tinycc, commit
c79fd485c2daab3c70707d5b20f49447d809d3e0, with changes of ours, under the same licence. Nothing here comes from it any more; what such a package has to go with it is in its
own `cc-<version>-source.tgz`.

The packages `cc`, `tetris`, `mail` and `irc` (../apps/README.md) have theirs in the repository they come from, beside them: all of this
in `cc-<version>-source.tgz`, Tetris in `tetris-<version>-source.tgz` and mail in
`mail-<version>-source.tgz` and irc in `irc-<version>-source.tgz`, whose `README.md` says which of the former it goes with.
