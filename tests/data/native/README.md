Our own programs, GPL-3.0-or-later; no library's code is in them.

The `.elf` files are for `test_native_elf` and the other tests of the loader, and the corpus of `fuzz_native_elf`: hello.c and
tables.c at -O2, args.c at -O0, of `sdk/examples`, made with `sdk/tools/gcc.sh` and GCC 16.2.

`tables-two.elf` is one in two parts (OS/ABI 65): tables.c at -O2 by our compiler with `-mfdpic` (`sdk/tools/cc.sh`). It is there so that
the tests of the loader have such a file wherever they run; `SOS_TCC_TWO` gives `tests/qemu/run.sh` more of them.

`gcc-two.elf` has the same form but is GCC's, which SOS doesn't take: tables.c and note.c with `-mfdpic -fPIE -O2` and a start that does
nothing, linked by GNU ld 2.47 for `arm-none-uclinuxfdpiceabi`.
