# libscreen: lists, pager and editor that programs share

`/var/lib/libscreen.so.1`, for programs with a full screen: a list with search, a pager, an editor, a typed line, and rows of a program's own.
Only root installs it, for everyone, and the library `libc` with it:

```
pkg install libscreen
```

The header comes with it, and `cc` finds both (`man cc`):

```
cc pick.c -o pick -lscreen
```

A program that needs it says so when it is missing. Its code is in memory once for all of them (`man progmem`).

**What it offers** is in [`sdk/view/libscreen.h`](../../sdk/view/libscreen.h), with what a program is promised; `sdk/tests/ui.c` is an example. The list
[`sdk/view/offers.txt`](../../sdk/view/offers.txt) has the version each name came with. A new name, or anything else new, raises the second number of the version here, a
repair the third. Once this is published, other people's programs are made with it, so nothing in the header can be taken back.

**Building it:** `sdk/tools/libc.sh`, then `sdk/tools/screen-so.sh`, or `just packages` for the package. On a PC only.
