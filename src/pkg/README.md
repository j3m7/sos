# pkg: packages

Apps as signed tar files, installed with what they need ([design](../../docs/design/packages.md); `man pkg`).

| File | What it does |
|---|---|
| `pkgcmd.c` | the `pkg` command, one shell job: finds, checks, downloads, unpacks; its states are at the top of the file |
| `pkgarea.c` | an area (the system's, a user's home), and putting a package in place there by renames |
| `pkgkeys.c` | the trusted keys: what a signature is worth, and `pkg key` |
| `pkgfile.c` | the `PKG` file (name, version, needs, every file with its SHA-256) and the repository's index |
| `pkgpack.c` | `pkg pack` and `pkg build`: a package made from an app's directory, one shell job; `make` is an inner line of it |
| `pkgrecipe.c` | an app's `PKG.in`: which files its package takes |
| `pkgplan.c` | whether every need is met after an install or removal, and the order to install in |
| `pkgsign.c` | `pkg key new`, and the key `pkg pack -s` signs with |
| `opensshkey.c`, `bcryptkdf.c` | OpenSSH's private key files, and the key a passphrase gives |
| `sshsig.c` | signatures as `ssh-keygen -Y sign` makes them, and the file of trusted keys |

`pkgfile.c`, `pkgrecipe.c`, `pkgplan.c` and `sshsig.c` are pure C.

- **The archive is read by `files/tarread.h`,** as `tar x` reads one, but its files are written here and not by
  `files/extract.h`: the only names that are ever made are those in the signed list.
- **What was checked is what counts.** `PKG` stays in memory from the check on, and every file unpacked is held
  to it. The archive is read a second time then, and it may be in a directory that others can write.
- **After a stop,** the names in `apps/` say what to do: `.new` was never whole and is thrown away, `.ready` is
  whole and is put in place, `.old` is on its way out, and alone it is a removal to finish (`pkgarea.h`). Each step makes one change, and doing
  a step again does no harm.

Tests: `tests/test_pkg.c` (the pure parts), `tests/test_pkg_cmd.c` (the command, in memory and over ext4, stopped
at every step, and with each call to the card failing once), `tests/pkg-packed.sh` (the apps' own packages, as `apps/pack.py` makes them),
`tests/fuzz/fuzz_pkg.c`. `pkg-packed.sh` also holds `pkg pack` to `pack.py`: the same `PKG` for each app in Lua.
