# gzip: gzip, gunzip and zcat as programs

The `gzip`, `gunzip` and `zcat` that were commands of the firmware until 1 January 2027, made from the same source ([`src/files/gzip.c`](../../src/files/gzip.c))
as a program for a Pico Plus 2 W. Words, options, messages and results are the same, so `man gzip`, `man gunzip` and `man zcat` hold, but for
what is below. It runs without privilege, with the rights of whoever starts it, and takes its memory from PSRAM for as long as it runs.

A firmware from before has the three commands itself, which come first: there the programs run by their paths, such as `/var/bin/gzip`. They need the
packages `libc` and `libcompress`, and an SOS whose `SOS_CALL_UNLINK_IF` takes size and date (2 January 2027 or newer): on an older one they
say `this SOS is too old for it` and leave every file as it is.

**One program under three names.** The three files are equal, and the program goes by the name that it was started by. On the card they take
80 KB more than one would; in memory their code is there once, however many of them run. Under another name it only says what its names are.

**What is different**

- **`-9` has a window of 32 KB,** as on a computer, and not 4 KB. Most files get about 10% smaller than with `-6`, long ones with repeats much
  more. A list of numbers can get larger, by up to a fifth. If the memory for it isn't there (`native -m` with less than 272K), it takes the 4 KB window.
- **Ctrl-C** ends it at once, without a `stopped:` line. The `.part` goes, and either the input is there or the whole output.
- **No** `busy: … is running in another shell`: several can run at the same time, each with its own memory.
- **No line in the log** at the end.
- **Compressed data to the output** in a script or a job without a terminal is written also where nothing takes it. To a terminal it is refused.
- **Another user's command may run between two of its steps.** So each step says which file it is about. What somebody else puts at the name of
  the input, the `.part` or the output isn't deleted and doesn't get the contents, and it gives the output neither mode nor owner. With `-f`
  the output replaces what is at its name, as ever. An input that was written to after it was read stays: `not deleted: it is another file now, or was
  written to`.
- **If the card is changed** while it runs, it stops and changes nothing on the other card.

## Building it

On a PC: `just packages` makes the package. `apps/gzip/build.sh` makes the three files, after `sdk/tools/build-self.sh`. The program has no
source of its own: the firmware's file layer by a program's calls (`card.c`) and the shell (`host.c`) are those of [`apps/tar`](../tar).
`tests/test.sh` tries the finished program in the emulator. The command's own tests (`tests/test_gzip.c`) run over the program too, but for those that
count a job's steps or the firmware's memory (`tests/CMakeLists.txt` lists them); tests of their own stop it, change the card or let
somebody else act before each of its calls.
