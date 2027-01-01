# tar: tar and unzip as programs

The `tar` and `unzip` that SOS has as commands of its own, made from the same sources ([`src/files`](../../src/files)) as programs for a
Pico Plus 2 W. Words, options, messages and results are the same, so `man tar` and `man unzip` hold, but for what is below. They run
without privilege on the second core, with the rights of whoever starts them, and take their memory from PSRAM for as long as they run.

With a firmware that has the two commands these come first, and the programs run by their paths, `/var/bin/tar` and `/var/bin/unzip`. They share `/var/lib/libc.so.1` and
`/var/lib/libcompress.so.1`, which only root installs (`pkg install libcompress`).

**What is different**

- **Ctrl-C** ends the program at once: no counts and no `stopped:` line. The file it was writing goes, and what was extracted whole stays.
  Directories it had made for an entry of their own, and hadn't given their date and mode yet, stay private (0700), all of them. One that
  a file in it needed first has the ordinary mode (0755) until its own entry comes, and from then on is no wider than that says.
  Extracting again doesn't open a private one, as a directory that is there is only narrowed. Remove what was extracted first, or use
  `chmod`.
- **Names** (`-v`, `tar t`, `unzip -l`) come a few at a time, within about a quarter of a second while it works.
- **`tar c` to the output** in a script or a job without a terminal writes the archive to the output also where nothing takes it, for want
  of `f`. If it fails with the archive cut, or with a file in it that couldn't be read whole, the command behind it is told so, as with
  the built-in one. A name that it skipped is a failure of
  `tar`, but the archive isn't cut, and the next command isn't told. An older SOS doesn't know that call
  (`SOS_CALL_OUTPUT_CUT`), and there nobody is told of any.
- **No line in the log** at the end.
- **Another user's command may run between two of its steps.** So each step says which file it is about: what somebody else puts in the
  place of a file or a directory that tar made keeps its contents, owner and mode, and tar says that it skipped the entry. What is in an
  entry's way is removed once. If something is there again, the entry is skipped: `something is in the way again`.
- **A directory in use** that is in the way of a file is said as `a directory in use is in the way`, also if it is your own.
- **No** `busy: … is running in another shell`: several of them can run at the same time, each with its own memory.
- **`tar c`** keeps two directories open at most, and not four. It reads each entry's date and mode after its name: one that has gone by
  then isn't in the archive.

**If the card is taken out** while one of them runs, and another is put in, it stops: `the card changed`. It changes nothing on the other
card, with one exception. If that happens just between its look at a file or an empty directory that is in an entry's way and the removal, one with
exactly the same path on the other card is removed.

## Building it

On a PC: `just packages` makes the package. `apps/tar/build.sh` makes the two programs, after `sdk/tools/build-self.sh`. Two files are
only the program's: `card.c` has the firmware's file layer by a program's calls, and `host.c` its shell. `tests/` has what is tried in
the emulator. The command's own tests (`tests/test_tar.c`, `tests/test_unzip.c`) run over the programs too, but for those that count a
job's steps, log lines or the firmware's memory (`tests/CMakeLists.txt` lists them); tests of their own stop a program, change the card or
let somebody else act before each of its calls.
