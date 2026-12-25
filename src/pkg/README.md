# pkg: packages

Apps as signed tar files ([design](../../docs/design/packages.md)). Only the parts with no card are here so far;
nothing in the firmware uses them yet, and it doesn't build them.

| File | What it does |
|---|---|
| `pkgfile.c` | the `PKG` file: name, version, needs, every file with its SHA-256 |
| `pkgplan.c` | whether every need is met after an install or removal, and the order to install in |
| `sshsig.c` | signatures made by `ssh-keygen -Y sign`, and the file of trusted keys |

Pure C, host tested (`tests/test_pkg.c`) and fuzzed (`tests/fuzz/fuzz_pkg.c`).
