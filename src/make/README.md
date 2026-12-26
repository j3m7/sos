# make: bringing files up to date

`make` reads a Makefile and runs the recipes of what is out of date ([man page](../../man/make.txt)). It is in every
build with native programs (`SOS_FEATURE_NATIVE`), which it exists for: compiling on the board.

| File | |
|---|---|
| `makefile.[ch]` | the language: a Makefile into files, rules and variables; what a recipe's line may hold. Pure C |
| `make.[ch]` | the walk over the files and the recipes, a shell job. Pure C over `shell.h` and `make_fs_t` |
| `make_fs.[ch]` | the card's side, and the command |

- **A part of GNU make, exactly.** What is accepted does what `make -r` does on a PC, and everything else is an error
  that names the line. `tests/test_make.c` holds it to that: it runs both over the same projects, some of them random
  (`MAKE_PROJECTS=1-1500 test_make random_patterns` for more). A feature that is added goes into that comparison.
- **Headers come from the compiler.** `-include` reads the `.d` files of `cc -MD`, one a pass, where the line stands.
  They may hold rules without a recipe and nothing else. GNU make also tries to remake every file it includes and then
  starts again; a rule that would do that is refused.
- **The shell runs the recipes.** Core 1 runs one thing at a time and can't start another, so `make` is a job on core
  0, and each line is an inner line of it (`shell_sub_start()`), as in `sh`.
- **SOS's shell takes `&&`, `;` or `<` for ordinary words**: `rm a && rm b` would remove `&&`. `mk_shell_line()`
  refuses such a line, before the first line of its recipe runs.
- **A half-written target is removed.** After Ctrl-C the program on core 1 still holds its file for a moment
  (`native_stopping()`), so `make_poll()` does it once the program has ended.
- **Times are the file layer's**, to the microsecond the clock has (`fs_now()`, not `time()`, which is behind by a
  fraction). Files copied from an archive or over SFTP have whole seconds. So two files can still have one time:
  `must_make()` takes what was made in this run as the later one.
