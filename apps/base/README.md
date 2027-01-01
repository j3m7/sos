# base: commands of SOS as programs

The full-screen commands that are to leave the firmware, in C over the shared library [`libscreen`](../libscreen/README.md), for a Pico
Plus 2 W. So far `less`; `edit` and `man` follow. There is no package of them yet: `pkg` refuses one with the name of a built-in command, and `less`
is one. Until the built-in goes, the program is started by its path:

```
/var/bin/less <file>
<command> | /var/bin/less
```

It needs the packages `libc` and `libscreen`, 1.1.0 or later. An older `libscreen` can't show a pipe: the program then says "Function not implemented".

## less

It has the keys and the search of the built-in `more` (`man more`), as its pager is the same source.

- **A file** is read as it is looked at, whatever its size.
- **A pipe** can be read while more of it arrives; `F` stays at its end. 256 KB are kept, where the built-in keeps 32: then it reads no more, and the text says so.
- **Ctrl-C** first stops reading a pipe that still brings something, and leaves after that. `q` leaves at once.
- **Without a terminal,** in the middle of a pipe or with its output in a file, it passes the text on as `cat` does.

## Building it

On a Linux PC, with the compiler and the libraries built as [cc's README](../cc/README.md) says: `apps/base/build.sh ../sos-cc -O2 <directory>`.
Its tests are `tests/less.sh`, part of `just test-sdk`.
