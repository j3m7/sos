# Licences

Our own code here is under the GNU General Public License, version 3 or later, as SOS is (../LICENSE).

## Files taken over from others

`libc/yasos/` is from https://github.com/matgla/yasos_libc, commit 7b5cd5f13995b43a1d3fb2d7d4a1c1f28991e07c
(2026-11-25), the last one in plain C. Only what the library needs was taken. By what the files say themselves:

| Files | Licence |
|---|---|
| those that name Mateusz Stadnik and the MIT permission text | MIT |
| `unistd.h`, `stdbool.h` | GNU GPL, version 3 or later |
| those that name Ali Gholami Rudi (neatlibc), and those with no notice of their own | ISC, the text in `libc/yasos/README` |
| parts from musl | MIT, `libc/yasos/COPYRIGHT.musl` |

Changed here: `stdio.c` (the digits of `%f` and `%g` come from `libc/fmt_float.c`, and `%e` was added; `fflush(NULL)`,
`fclose()` and what a failed write leaves; precision, `%n`, `%a`, mode "x", `fseek()`, `ftell()`, `fmemopen()`,
`setvbuf()`, `fwrite()` at a line's end, `dprintf()`, `fputc()`'s result, `getdelim()` without memory), `atoi.c` (bases that
don't exist), `scanf.c` (`setbuf()`, `fgets()` with no room, streams in memory; its `scanf()` family is in `scan.c`), `stdio.h` (the list of open streams), `stdlib.c`
(`strtod`, `strtof`, `strtold` and `atof` moved to `libc/strtod.c`; `exit()` flushes every stream; `itoa()`, `srandom()`, 33 `atexit()`
handlers), `limits.h` (`PATH_MAX`, `CHAR_MIN`, `CHAR_MAX`), `noos/malloc.c` (`realloc()` at the heap's end),
`string.c` (`strrchr()`, `strerror()`), `stringc.c` (`strncpy()`, `strstr()`), `strings.c` (`strncasecmp`),
`math_runtime.c` (`ilogb()`), `setjmp.h` (the size of `jmp_buf`; its code is `libc/setjmp.S`), `assert.c` (plain C). Left out, because they
don't say where they are from: `localtime.c` and `strftime.c`.

`libc/musl/` is from musl 1.2.5 (https://musl.libc.org), its `src/math`, `acosh.c` and `acoshf.c` from commit 35ae119d
(2026-12-21): MIT, with parts by Sun Microsystems, David Schultz, Stephen L. Moshier and Arm under licences like it, as each file and `libc/musl/COPYRIGHT` say. The files are
unchanged; what they ask of musl's own headers is in `libc/musl/private/`.

Not in this repository, but fetched by `tools/build-cc.sh` from https://github.com/j3m7/tinycc (the commit is in that script): our compiler, TinyCC
(https://repo.or.cz/tinycc.git) with a code generator for this processor, GNU Lesser General Public License 2.1. A program that uses doubles, or
divides 64-bit numbers, has parts of its run time library in it; ours, `lib/thumb*`, may be copied and used in any way as long as their notice stays ("Copyright (c) 2026 Julio Martinez. Copying and distribution of this file, with or without modification, are permitted in any medium without royalty provided the copyright notice and this notice are preserved. This file is offered as-is, without any warranty."); `stdatomic.c` and `builtin.c` are TinyCC's. Whoever passes on `out/cc` has to
pass on those sources as well: `cc-<version>-source.tgz` has them in `sdk/tinycc`, and those a board compiles in `board/tinycc`, unchanged.

The compiler before ours, for comparisons only, is fetched by `tools/build-tcc.sh` from https://github.com/j3m7/tinycc-matgla: the TinyCC fork
https://github.com/matgla/tinycc, commit c79fd485c2daab3c70707d5b20f49447d809d3e0, under the same licence, as are the changes in `patches/`. No program in a package has anything of it; `cc-<version>-source.tgz` has the script and `patches/`, as all of this directory.

The packages `cc`, `tetris`, `mail` and `irc` (../apps/README.md) have theirs in the repository they come from, beside them: all of this
in `cc-<version>-source.tgz`, Tetris in `tetris-<version>-source.tgz` and mail in
`mail-<version>-source.tgz` and irc in `irc-<version>-source.tgz`, whose `README.md` says which of the former it goes with.
