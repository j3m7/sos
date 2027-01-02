# base: commands of SOS as programs

The full-screen commands that are to leave the firmware, in C over the shared library [`libscreen`](../libscreen/README.md), for a Pico
Plus 2 W. They are `less`, `edit`, `man` and `watch`, and `just packages` makes the package `base` of them. As long as the firmware has commands of these
names they come first, which `pkg install` says too, and the programs are started by their path:

```
/var/bin/less <file>
<command> | /var/bin/less
/var/bin/edit <file>
/var/bin/man [<topic>]
/var/bin/watch [-n <seconds>] <command line>
```

They need the packages `libc`, and `libscreen` 1.2.0 or later (1.1.0 for `less`, 1.0.0 for `man`): with an older one they don't start, and SOS says what is missing. `edit`
needs a firmware with the call `SOS_CALL_TAKE_PERM` (after 1 January 2027). With an older one it says so and doesn't start.

## less

It has the keys and the search of the built-in `more` (`man more`), as its pager is the same source.

- **A file** is read as it is looked at, so it may be large (up to 4 GB).
- **A pipe** can be read while more of it arrives; `F` stays at its end. 256 KB are kept, where the built-in keeps 32. Then it reads no more, and the end of the text says so, as it does when the rest can't be read.
- **Ctrl-C** first stops reading a pipe that still brings something, and leaves after that. `q` leaves at once.
- **Without a terminal,** in the middle of a pipe or with its output in a file, it passes the text on as `cat` does.

## edit

It has the keys of the built-in `edit` (`man edit`), as its editor is the same source, and saves in the same steps: the text goes to `<file>.~save`, is
named `<file>.~edit` once it is whole and on the card, and then replaces the file. So whenever the power goes, the last text saved is whole under one name or another,
and the next start opens it or, if it is in a `.~save`, names it. What differs from the built-in:

- **It needs an SOS whose `SOS_CALL_UNLINK_IF` takes size and date** (2 January 2027 or newer). On an older one it says `this SOS is too old for it` before the screen
  opens, and no text is written that can't be saved.
- **The text may grow to 128 KB,** whatever its size was when it was opened.
- **It opens every file that its user may read,** also those under `/sys` and `/var/conf`. The text is then in the PSRAM while it is edited, where the built-in keeps those in the chip's own memory.
- **A program that is ended in the middle of a save** leaves no half `.~save`: SOS removes it. After a power cut it stays, as with the built-in.
- **Ctrl-\ ends it at once,** as every program, and so do `kill` and `core1 stop`: what wasn't saved is gone. The built-in ignores that key.
- **Somebody else's change while a save writes** is asked about as well, up to the last rename: nothing of the refused save stays beside the file. If the power goes
  just between the last two renames, the next start offers a `.~edit` that may be made from the text before such a change.
- **Another file at the name,** and not the one that was opened with something else in it, is said as such: `another file has that name now`. Ctrl-S again
  replaces it, and the text has the mode of the file that was opened; root's is then root's own. The answer is for that one file: for a later one `edit` asks again.
- **A file that another user's program is writing** isn't replaced, as it would change hands: the text is in the `.~edit`, and the next Ctrl-S tries again.
- **If SOS has no memory left for the screen,** `edit` ends, and what wasn't saved is in `<file>.~save`. It says so.
- **A file that was deleted while root edited it** comes back as root's, with its old mode. `edit` says so when the file's owner has changed.

## man

It lists the manual pages and shows one, those in `/sys/man` before those in `/var/man`, as the built-in `man` does (`man man`), and in a pipe or into a file it
writes the page's text. What differs:

- **`man install` stays in the firmware.** Any user may ask for it, and it writes to `/sys/man`, which a program of theirs can't. Without pages this program says so, and doesn't offer the download.
- **What can't be read or written** is an error for the list too: a list that says nothing is whole. Only a page whose first lines can't be read stands there without its description.
- **The list has every page,** where the built-in stops at 256 in a directory.

## watch

It runs a command line every few seconds and shows what it says, with the options, keys and header of the built-in `watch` (`man watch`). SOS runs the lines
([docs/design/program-lines.md](../../docs/design/program-lines.md)), which it does only for a program that carries a mark for it; of those in this package only `watch` does. What differs:

- **A pattern is expanded once, at the start,** as on Linux: `watch ls *.log` always lists the files that were there then. `watch 'ls *.log'` looks anew at each run.
- **A line that can't be watched** is said after the screen has opened and closed again.
- **The serial console's own commands are refused in a line,** for root too: `passwd`, `setup`, `wifi ap on` and the like.
- **A line can use your SSH key:** `watch 'ssh <host> uptime'` logs in as you do at the prompt, each time.
- **Started by root,** each different line that it runs is in the system log.
- **Ctrl-\ and `kill` end it,** with the line that runs.

- **A pattern that matches many files** can make the line too long (256 bytes): quote it. A tab or another control character in the line is refused.
- **Words are shown, and logged, quoted** where the shell needs it: `watch echo 'a b'` says `echo 'a b'`.
- **It can't be at the end of a pipe:** `<command> | watch <line>` is refused.
- **`sudo` in a line is refused,** also within a minute of your password: start `sudo /var/bin/watch <line>`.

It needs a firmware that has this call. **`pkg` of an older one refuses this whole package** from version 1.1.0 on, `less`, `edit` and `man` with it, because
`watch` was a name that only SOS could have: flash first, then install.

## Building them

On a Linux PC, from the top of this repository:

```
sdk/tools/build-cc.sh build-cc          # the compiler, once
sdk/tools/libc.sh build-cc              # the two libraries
sdk/tools/screen-so.sh build-cc
apps/base/build.sh build-cc -O2 <directory>
```

On a board with the package `cc`, from the source package's `apps/base`:

```
cc -O2 -I../../src -I../../sdk/view -heap-size=327680 less.c /var/lib/libscreen.so.1 -o less
cc -O2 -I../../src -I../../sdk/view -heap-size=32768 -runs-lines watch.c /var/lib/libscreen.so.1 -o watch
cc -O2 -I../../src -I../../sdk/view -heap-size=262144 edit.c /var/lib/libscreen.so.1 -o edit
cc -O2 -I../../src -I../../sdk/view -heap-size=65536 man.c ../../src/man/man_topic.c ../../src/shell/termtext.c /var/lib/libscreen.so.1 -o man
```

The tests are `tests/less.sh`, `tests/edit.sh`, `tests/man.sh` and `tests/watch.sh`, part of `just test-sdk`.
