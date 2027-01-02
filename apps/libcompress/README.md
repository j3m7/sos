# libcompress: compression that programs share

`/var/lib/libcompress.so.1`, for programs made to use it. It has zlib 1.4, for deflate, zlib and gzip data: the one SOS itself has, unchanged. Only root
installs it, for everyone:

```
pkg install libcompress
```

A program that needs it says so when it is missing. `cc` makes one with zlib's usual name, and zlib's usual header, both from this package (`man cc`):

```
cc pack.c -o pack -lz
```

**Why it isn't called libz.** A program can use four shared libraries at most. So all kinds of compression are to be in this one: another kind comes with a new
version, if something needs it, and none goes away.

**What it offers** is the list [`sdk/compress/offers.txt`](../../sdk/compress/offers.txt), with the version each name came with. Left out: zlib's functions
for files (`gzopen()` and so on) and `inflateBack()`. A program that uses one gets an error from `cc`. A new name, or anything else new, raises the second number of the version
here; a repair, or a newer zlib, raises the third. What programs can't use any more would be `libcompress.so.2`, in the package `libcompress2`
([design](../../docs/design/shared-code.md)).

**Building it:** `sdk/tools/build-self.sh` with the compiler (it calls `sdk/tools/compress.sh`), or `just packages` for the package. On a PC only.
