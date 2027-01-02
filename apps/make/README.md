# make: bringing files up to date

`make` reads a Makefile and runs the recipes of what is out of date ([man page](../../man/make.txt)). Until 2 January 2027 it was a command of the
firmware; now it is a program for a Pico Plus 2 W, in C, with the same words, language and messages.

| File | |
|---|---|
| `makefile.[ch]` | the language: a Makefile into files, rules and variables; what a recipe's line may hold |
| `make.[ch]` | the walk over the files and the recipes, over the few functions at the end of `make.h` |
| `sos.c` | those functions on a board, by a program's calls |

- **A part of GNU make, exactly.** What is accepted does what `make -r` does on a PC, and everything else is an error
  that names the line. `tests/test_make.c` (with SOS's host tests) holds it to that: it runs both over the same projects, some of them random
  (`MAKE_PROJECTS=1-1500 test_make random_patterns` for more). A feature that is added goes into that comparison.
- **Headers come from the compiler.** `-include` reads the `.d` files of `cc -MD` where the line stands.
  They may hold rules without a recipe and nothing else. GNU make also tries to remake every file it includes and then
  starts again; a rule that would do that is refused.
- **SOS's shell runs the recipes,** each line by `SOS_CALL_RUN` with `SOS_RUN_THROUGH` ([program-lines.md](../../docs/design/program-lines.md)), so the
  program is linked with `-runs-lines`. The lines have the rights of who started `make`, never `sudo` and never the serial console's.
- **SOS's shell takes `<`, `$X` or `(` for ordinary words.** `mk_shell_line()` refuses such a line, before the first line of its recipe runs.
- **A half-written target is removed.** After Ctrl-C SOS ends the line and gives `make` 5 seconds without a terminal. The program that was stopped has
  its file open a moment longer, so `clean()` tries again. Nobody sees what `make` says then: it goes to the system's log.
- **Root's `make` reads no Makefile that others can change.** The rule is the firmware's own ([`untrusted.c`](../../src/files/untrusted.c)).
- **Times are the file layer's**, to the microsecond the clock has. Files copied from an archive or over SFTP have whole seconds. So two files can
  still have one time: `must_make()` takes what was made in this run as the later one.

`build.sh` makes it, `tests/test.sh` tries the finished program in the emulator.
