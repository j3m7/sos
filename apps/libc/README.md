# libc: the C library that programs share

`/var/lib/libc.so.1`, for programs made to use it: they are smaller on the card, and in memory its code is there once for all of them
(`man progmem`). Only root installs it, for everyone:

```
pkg install libc
```

The headers come with it, in `/var/include`, so they are always those of the library that is installed.

A program that needs it says so when it is missing. `pkg remove libc` is refused while an installed package needs it.

**What it offers** is the list [`sdk/libc/offers.txt`](../../sdk/libc/offers.txt), with the version each name came with. A new name, or anything else new, raises
the second number of the version here; a repair raises the third. A name never goes away: programs that can't use the library any more
would get `libc.so.2`, in the package `libc2` ([design](../../docs/design/shared-code.md)).

**Building it:** `sdk/tools/libc.sh`, or `just packages` for the package. On a PC only.
