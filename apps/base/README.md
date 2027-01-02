# base: commands of SOS as programs

The full-screen commands that were in the firmware until 1 January 2027, in C over the shared library [`libscreen`](../libscreen/README.md), for a Pico
Plus 2 W. They are `less`, `edit` and `man`, and [`pkg`](pkg/README.md), the package manager, which is no full-screen command and uses no library. `just packages` makes the package `base` of them. A firmware from before
has commands of these names, which come first: there the programs are started by their path, `/var/bin/less`.

```
less <file>
<command> | less
edit <file>
man [<topic>]
pkg install|update|remove|list ...
```

The first three need the packages `libc`, and `libscreen` 1.2.0 or later (1.1.0 for `less`, 1.0.0 for `man`): with an older one they don't start, and SOS says what is missing. `edit`
needs a firmware with the call `SOS_CALL_TAKE_PERM` (after 1 January 2027). With an older one it says so and doesn't start.

## less

It has the keys and the search of the built-in `more` (`man more`), as its pager is the same source.

- **A file** is read as it is looked at, so it may be large (up to 4 GB).
- **A pipe** can be read while more of it arrives; `F` stays at its end. 256 KB are kept, where `more` keeps 32. Then it reads no more, and the end of the text says so, as it does when the rest can't be read.
- **Ctrl-C** first stops reading a pipe that still brings something, and leaves after that. `q` leaves at once.
- **Without a terminal,** in the middle of a pipe or with its output in a file, it passes the text on as `cat` does.

## edit

`man edit` has its keys. It saves in steps: the text goes to `<file>.~save`, is
named `<file>.~edit` once it is whole and on the card, and then replaces the file. So whenever the power goes, the last text saved is whole under one name or another,
and the next start opens it or, if it is in a `.~save`, names it. What differs from the `edit` that was in the firmware:

- **It needs an SOS whose `SOS_CALL_UNLINK_IF` takes size and date** (2 January 2027 or newer). On an older one it says `this SOS is too old for it` before the screen
  opens, and no text is written that can't be saved.
- **The text may grow to 128 KB,** whatever its size was when it was opened.
- **It opens every file that its user may read,** also those under `/sys` and `/var/conf`. The text is then in the PSRAM while it is edited.
- **A program that is ended in the middle of a save** leaves no half `.~save`: SOS removes it. After a power cut it stays.
- **Ctrl-\ ends it at once,** as every program, and so do `kill` and `core1 stop`: what wasn't saved is gone.
- **Somebody else's change while a save writes** is asked about as well, up to the last rename: nothing of the refused save stays beside the file. If the power goes
  just between the last two renames, the next start offers a `.~edit` that may be made from the text before such a change.
- **Another file at the name,** and not the one that was opened with something else in it, is said as such: `another file has that name now`. Ctrl-S again
  replaces it, and the text has the mode of the file that was opened; root's is then root's own. The answer is for that one file: for a later one `edit` asks again.
- **A file that another user's program is writing** isn't replaced, as it would change hands: the text is in the `.~edit`, and the next Ctrl-S tries again.
- **If SOS has no memory left for the screen,** `edit` ends, and what wasn't saved is in `<file>.~save`. It says so.
- **A file that was deleted while root edited it** comes back as root's, with its old mode. `edit` says so when the file's owner has changed.

## man

It lists the manual pages and shows one, those in `/sys/man` before those in `/var/man` (`man man`), and in a pipe or into a file it
writes the page's text. What differs from the `man` that was in the firmware:

- **It installs no pages.** Without any on the card it says so.
- **What can't be read or written** is an error for the list too: a list that says nothing is whole. Only a page whose first lines can't be read stands there without its description.
- **The list has every page.**

## Building them

On a Linux PC, from the top of this repository:

```
sdk/tools/build-cc.sh build-cc          # the compiler, once
sdk/tools/libc.sh build-cc              # the two libraries
sdk/tools/screen-so.sh build-cc
sdk/tools/compress.sh build-cc          # zlib, for pkg
apps/base/build.sh build-cc -O2 <directory>
```

`pkg/build.sh` makes `pkg` alone.

On a board with the package `cc`, from the source package's `apps/base`:

```
cc -O2 -I../../src -I../../sdk/view -heap-size=327680 less.c /var/lib/libscreen.so.1 -o less
cc -O2 -I../../src -I../../sdk/view -heap-size=262144 edit.c /var/lib/libscreen.so.1 -o edit
cc -O2 -I../../src -I../../sdk/view -heap-size=65536 man.c man_topic.c ../../src/shell/termtext.c /var/lib/libscreen.so.1 -o man
```

`pkg` is made on a PC.

The tests are `tests/less.sh`, `tests/edit.sh`, `tests/man.sh` and `tests/pkg.sh`, part of `just test-sdk`.
