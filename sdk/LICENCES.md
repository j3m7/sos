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
(`strtod`, `strtof`, `strtold` and `atof` moved to `libc/strtod.c`; `exit()` flushes every stream; `itoa()`, `srandom()`, 32 `atexit()`
handlers), `limits.h` (`PATH_MAX`, `CHAR_MIN`, `CHAR_MAX`), `noos/malloc.c` (`realloc()` at the heap's end),
`math_runtime.c` (`ilogb()`), `setjmp.h` (the size of `jmp_buf`; its code is `libc/setjmp.S`). Left out, because they
don't say where they are from: `localtime.c` and `strftime.c`.

`libc/musl/` is from musl 1.2.5 (https://musl.libc.org), its `src/math`, `acosh.c` and `acoshf.c` from commit 35ae119d
(2026-12-21): MIT, with parts by Sun Microsystems, David Schultz, Stephen L. Moshier and Arm under licences like it, as each file and `libc/musl/COPYRIGHT` say. The files are
unchanged; what they ask of musl's own headers is in `libc/musl/private/`.

The folders `string`, `ctype`, `stdlib`, `time`, `locale` and `errno` in `libc/musl/` are from musl's `src/` at the same commit
35ae119d, under musl's MIT licence (`libc/musl/COPYRIGHT`), all unchanged. What they ask of musl's own headers is in
`libc/musl/private/`: `atomic.h` has two functions of musl's `src/internal/atomic.h`, `ctype.h` the macros of its `<ctype.h>`.
`libc/include/langinfo.h`, `struct lconv` in `libc/yasos/locale.h` and the error numbers that were missing in
`libc/yasos/errno.h` are musl's too. musl's zones and its `setlocale()` were left out: `libc/zone.c` and `libc/locale.c` are ours.

They took the place of the functions of those names in `libc/yasos/`: `ctype.c`, `qsort.c`, `string.c`, `stringc.c` and
`strings.c` are gone, `string_safe.c` keeps `memset_explicit()`, `atoi.c` the `strtol()` family. In its headers `memchr()`,
`strncpy()`, `qsort()` and `strftime()` have the types of the C standard, `time_t` has 64 bits, `errno` is behind
`__errno_location()`, the locale's numbers are musl's, and `strchrnul()`, `qsort_r()`, `strcoll()`, `strxfrm()` and `difftime()`
were added.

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
