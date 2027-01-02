# Packages: design note

Status (2026-12-25): **written; the repository isn't there yet (§12).** `pkg` downloads, installs,
lists and removes apps that come as one signed tar file each, and checks what they need. It builds on [archives.md](archives.md) (`tar`,
`files/tarread.h`) and [run-by-name.md](run-by-name.md) §7, which left an `app install` for later.

## 1. The problem

- An app of several files is a directory in `apps` and a launcher in `bin`. Before this, a script on a
  workstation copied them over SFTP, all apps at once, into one user's home.
- Apps use each other's modules (`geom` needs `tui`; `foil` needs `airfoils`), and nothing says so
  until a `require` fails.
- Nothing records which version is installed, or which files to remove.

## 2. Decisions

| # | Question | Answer |
|---|---|---|
| 1 | Where packages come from | **Taken** (the user): downloaded from a repository (§6): a branch of `sos`, where the apps are to live (`apps/`, the user, 2026-12-25). An archive on the card works too |
| 2 | May a user's package use a system one | **Taken:** no, each area is complete in itself, but for shared libraries (§4) |
| 3 | Version rules | **Taken:** "at least this version" only; one version of a package per area (§3) |
| 4 | Who installs system packages | **Taken:** root only (§4) |
| 5 | Signatures | **Taken:** packages are signed, and the trusted keys are a file on the card (§7) |
| 6 | The signature's form | *Recommended:* OpenSSH's (`ssh-keygen -Y sign`), Ed25519 keys only (§7) |
| 7 | What is signed | *Recommended:* `PKG`, which holds every file's SHA-256 (§3) |
| 8 | Unsigned packages | **Taken:** refused, but for `--unsigned` with an archive on the card, root's too; never for a download (§7) |
| 9 | Where the trusted keys are | *Recommended:* `/var/conf/pkg/keys`, root's, for system and users' installs alike (§7) |
| 10 | Scripts run at install or removal | *Recommended:* none, ever |
| 11 | What `pkg` is written in | C. In the firmware at first; since 2027-01-01 a program (the user): no application is in the image (§13) |

## 3. The package

A `.tar` or `.tgz` named `<name>-<version>.tgz`, laid out as it lands:

```text
apps/foil/PKG          what it is, and every file's hash: the archive's first entry
apps/foil/PKG.sig      PKG's signature: the second
apps/foil/foil.lua     the app and its modules
bin/foil               its launchers
tab/foil               what Tab offers after that launcher's name (program-tab.md)
man/foil.txt           its manual pages (system installs only: man reads /var/man)
sys/man/ls.txt         a page of SOS's own manual, for /sys/man (§4; only root installs such a package)
lib/libfoil.so.1       a shared library for native programs (§4; only root installs such a package)
lib/libfoil.so         what the compiler reads for -lfoil
include/foil.h         headers, in directories or not (§4; only root installs such a package)
```

So `tar tf` shows what a package holds, and any tar makes one. `PKG` is text, a key a line:

```text
name: foil
version: 1.2.0
about: 2D airfoil analysis
needs: airfoils >= 1.0.0, tui
board: psram
file: 9f86d081884c7d659a2feaa0c55ad015a3bf4f1b2b0b822cd15d6c15b0f00a08 apps/foil/foil.lua
file: 60303ae22b998861bce3b28f33eec1be758a213c86c93c076dbe9f558c11c752 bin/foil
```

- **`name`** is the first line, **`version`** the second. A name is `a-z`, `0-9` and `-`, starting with a
  letter, at most 32 bytes. A version is one to three numbers with dots, compared as numbers (`1.2` is `1.2.0`).
- **`needs`:** up to 8 names, each with `>= <version>` or without.
- **`board: psram`:** for a board with PSRAM. `pkg` runs on no other.
- **`file`:** every other file but `PKG.sig`, with its SHA-256, sorted by path as bytes. A path is
  `apps/<name>/...`, `bin/<name to type>`, `tab/<the same>`, `man/<topic>.txt`, `sys/man/<topic>.txt`, `lib/<name>.so.<number>`, `lib/<name>.so` or `include/...`; nothing else can be listed.
- **The archive must match the list.** An entry that isn't listed, a link, a file whose hash differs or
  a listed file that is missing refuses the whole package.
- An unknown key is refused, so an older SOS doesn't half understand a newer package.
- `PKG` is at most 32 KB: about 250 files.

## 4. Where it goes

| Shell | Apps | Launchers | For Tab | Pages | Shared libraries | Headers |
|---|---|---|---|---|---|---|
| root | `/var/apps/<name>` | `/var/bin` | `/var/tab` | `/var/man` | `/var/lib` | `/var/include` |
| a user | `~/apps/<name>` | `~/bin` | `~/tab` | none, said once | refused: only root installs them | refused: the same |

- **Only root installs, updates or removes a system package.** The file layer enforces it as well:
  those directories are root's, 0755.
- **An area is complete in itself.** Apps find modules beside them (`../airfoils`), so what a
  package needs must be in the same area. A user may install a second copy of a system package. It
  costs card space, and root's removals can't break a user's app.
- **Shared libraries are the exception** ([shared-code.md](shared-code.md)): a native program finds them in `/var/lib` only,
  whoever starts it. So:
  - **A package's name begins with `lib` exactly when it has one.** The name alone then says that root has to install it, in `needs` and in
    the index too. Another package with such a name is refused, and a library in a package with another name.
  - A need with such a name is looked for among the system's packages, also for a user's install. It is never downloaded for a user: `irc needs libc >= 1.2.0, which
    only root can install: 'pkg install libc' as root`, before anything else is downloaded.
  - **No version takes a library away** that the one before had, not with `-f` either. When old programs can't use a library any more, it gets
    the next number and a package of its own: `libc2` with `libc.so.2`, beside `libc`.
  - Two packages can't have the same one, as with launchers.
  - `pkg remove` refuses while a package of the system needs it. Programs in homes don't hold it back, or any user could. It says that they won't start any more.
  - It is put in place before the launchers. Programs that run keep the code they have. While one is starting, the file is being read:
    `pkg` then tries again for 5 seconds. It asks before
    the step after which an install or a removal has to be finished, for launchers and pages too: a file that stays in use costs this one run, and nothing is
    changed. Only a file that is opened after that can leave something for the next run to finish. An ordinary user's reader never holds root up: it loses the file,
    also when the run is then given up for another one.
- **Any package may bring headers** (the user, 2027-01-01), not only a library's. They are for everybody, in `/var/include`, where `cc` looks, so root
  installs such a package. The file list says that it is one; a user's install is refused before anything is changed. No two packages have the same header, or
  one a file where the other has a directory. Directories there belong to no package: they are made with a header, and go when the last file in them goes.
- **SOS's own manual is a package too, and its pages go to `/sys/man`** (the user, 2027-01-01: `/sys` is for the system's own files). A page is listed as
  `sys/man/<topic>.txt`; no other path in `/sys` can be listed, so no package reaches the logs or the runtimes' gates there.
  - Root alone installs such a package: a user's install is refused before anything is changed.
  - Nothing says which package may have such pages. No two have the same one, and a file there that is no package's is replaced only with `-f`.
  - The package is `man-pages` (`apps/man-pages/PKG.in`). `sys-man: man` takes the pages from `man/`, so a new page is in it without a line anywhere. Only
    `pack.py` knows that line. Once the package is published, a changed page needs a new version number there, as any app's file does.
  - A `pkg` from before this refuses it: `base` has to be updated first.
- **A program can say what Tab offers after its name** in a text file, `tab/<program>`: how to write one is in
  [program-tab.md](program-tab.md) §4. It goes beside the directory of the launchers, in a user's area too. Two packages can't have
  the same one. `pack.py` and `pkg pack` refuse one for a program that the package hasn't. A `pkg` from before this refuses such a package, whole,
  and `base` is one, which `pkg` itself comes in: on a board with the older one, copy the new `pkg` to `/var/bin` first.
- **`apps/<name>/PKG` is the record.** The installed packages are the directories in `apps` that have
  one; there is no database to disagree with the card.
- **Modes are `pkg`'s, not the archive's:** directories and launchers 0755, files 0644, owned by
  whoever installs, so that everybody may run what root installs.
- An app keeps no data in its own directory: an update or removal deletes it.

## 5. The commands

```text
pkg install [-f] <name>...       download and install or update, with what it needs
pkg install [-f] [--unsigned] <archive>...    the same from the card (a word with a / or .tgz)
pkg update [<name>...]           what the repository has newer; no name: everything in this area
pkg available [<text>]           what the repository has
pkg remove [-f] <name>...        -f: also base, which has pkg itself
pkg list                         this shell's area, then the system's
pkg info <name>|<archive>        PKG, who signed it, and for an archive what is missing
pkg key                          the trusted keys: name and fingerprint
pkg key add <file>               root: shows the fingerprint, asks for 'yes'
pkg key remove <name>            root
pkg key new <file> [<name>]      a key to sign with, under a passphrase
pkg pack [-f] [-s <key>] [<directory>]   a package made from an app's directory (`PKG.in`), signed with -s
pkg build [-f] [-s <key>] [<directory>]  the same for an app with nothing to compile; for a program in C it says which lines to type (§13); not root
```

**Install:**

1. **Check, changing nothing installed.** Read each `PKG` and check its signature. For a need that isn't met,
   an archive is looked for beside the one named, or in the repository's index if a name was given.
   Put them in order, needs first.
   Refuse, with every reason at once: a need not met, a circle, an update that an installed package's
   `needs` doesn't allow, a `bin` name that only SOS may have (below), or that another package or file has.
   An older version, or the same one, needs `-f`; so does replacing an app or program that no package has.
   The name of a built-in command is no reason to refuse: the built-in comes first, as always. So a package can be there before the firmware that goes without the command. Names that **only SOS may have**
   are refused also where the firmware has no such command: those that ask for passwords or keys (`sudo`, `passwd`, `ssh`, `wifi`, `sd` ...),
   that say who may do what and what is installed (`user`, `key`, `native`, `chmod` ...), and that say what a name means or whose the shell
   is, or run other commands (`which`, `help`, `whoami`, `sh`, `time` ...). The list is `pkg_name_sos_only()` in [sosnames.c](../../apps/base/pkg/sosnames.c). `pkg` itself may come with the package `base` alone.
2. **Unpack** into `apps/.new`, private to whoever installs, checking each file against `PKG`. `pkg` writes the
   files itself, not `files/extract.h`: only names in the list are ever made. When it is whole and on the card,
   `.new` is renamed `.ready`: from then on the install is finished, not undone.
3. **Put in place** by renames: the old `apps/<name>` to `apps/.old`, the new one in, then shared libraries,
   the headers, the pages and the launchers. What the old version had and the new one hasn't goes too. Delete `.old`.

- An error or Ctrl-C before step 3 leaves what was installed as it was.
- A power cut in step 3 can leave the app missing or the launchers old. The next `pkg` command that
  changes the area sees `.ready` and finishes it, or `.new` and throws it away, before anything else.
- With several packages each is put in place before the next is unpacked, so a stop leaves whole
  packages.
- The last line names the programs added and their kind (`foil (lua)`). A shell script that root
  starts by name runs as root; a Lua app doesn't. So the kind matters to root.

**Remove:** refused while an installed package needs it. The directory goes first, by one rename to `.old`, so a
package in use stays whole; then its launchers, pages and libraries, by the `PKG` in `.old`, then `.old`. An `.old` without a
`.ready` is a removal, which the next run finishes. Of several, what needs another goes before it. What it needed
stays.

## 6. Downloads

- **The repository** is a directory at an `https://` URL: a file `index` and the archives beside it.
  Built in: `https://raw.githubusercontent.com/j3m7/sos/packages/`, a branch that holds only
  those. Its root (ISRG Root X1) must be approved on the board
  ([tls.md](../tls.md)). It serves public repositories
  only without a login.
- **Another one:** its URL in `/var/conf/pkg/source`, root's. One repository at a time.
- **`index`** has a block per archive: `name`, `version`, `about`, `needs`, `board`, `archive` (the file
  name) and `size`. Up to 64 KB.
- **The index is a hint, not trusted.** It says what to fetch. Everything it said is read again from
  the signed `PKG`: a name or version that differs is refused, and what only the index said was needed is left
  out. So it isn't signed. What a
  dishonest server could still do is hide an update or offer an older signed version; an older one
  doesn't replace a newer without `-f`.
- **Downloads go to `apps/.get`** and are deleted after the install. No redirects.
- An archive's name holds its version, and a published one is never changed. A fix is a new version.
- **What would be downloaded** is listed with sizes before it starts.

## 7. Signatures and trusted keys

- **The signature is OpenSSH's** (SSHSIG, `ssh-keygen -Y sign -n sos-package`), over `PKG`. The tools
  to make a key, protect it with a passphrase, sign and check are on every computer, and the release tags
  are signed this way already. The name `sos-package` in it keeps a signature made for
  something else, such as a git commit, from passing for a package's.
- **Ed25519 keys and SHA-512 only.** Both are in the firmware for SSH.
- **`PKG` holds the hashes,** so one short check at the start covers every file. The package stays
  one file, and works from a card with no network.
- **The trusted keys are `/var/conf/pkg/keys`,** a line each as in `authorized_keys`:
  `ssh-ed25519 AAAA... <name>`. `/var/conf` is root's, so only root adds one, with `pkg key add` or an
  editor. Users' installs use the same keys. A line that can't be read is skipped and named by `pkg key`.
- **No hash of that file is kept in the configuration,** unlike the TLS roots'. Whoever can change it
  behind SOS's back, with the card in a PC, can change `/var/apps` as easily.
- **No key is built in.** A new card trusts nobody until `pkg key add`.
- **`--unsigned`** takes an archive on the card with no signature, or one by an unknown key, and says
  so. Only the archives named: a need found beside one has to be signed, or whoever can write to that directory
  would choose what is installed. It is for one's own apps while writing them. It gives nothing `tar xf` doesn't. A signature
  that is there and wrong, or a file that doesn't match its hash, is refused even then.
- **`pkg list` marks** what was installed unsigned or by a key no longer trusted. Removing a key
  doesn't remove its packages.
- **The signing key** should be one of its own, not the release key. The repository's stays on its owner's computer.
- **A key can be made and used on a board** (`pkg key new`, `pkg pack -s`): a private key file as `ssh-keygen` makes
  it, Ed25519 under a passphrase (bcrypt, AES-256-CTR), so that it can be backed up and used on a computer too.
  It isn't sealed to the board: a lost board would end every update its packages could get. The passphrase is asked
  for each time and nothing keeps it; the open key alone is in the program's memory until `PKG` is signed. A key without a passphrase is refused. Opening a key takes 13 s on a Pico 2 W at 150 MHz, with the 32 rounds
  `ssh-keygen` writes; another session's answers meanwhile took 31 ms at the median (13 when idle) and 0.5 s at most.

## 8. What it doesn't do

- **No signed index, no key expiry, no revocation list:** removing a key is by hand.
- **`build-needs`** in `PKG.in` says what a build needs, as OpenBSD's ports have it: `pkg build` looks for it, and for the libraries in `needs`, as those bring
  the headers. It isn't in `PKG`: who installs the package needs none of it. What a program really uses is compared with `needs` when it is packed, here and
  by `pack.py`: a library that it names and `needs` doesn't is refused.
- **No upper version limits, alternatives, or removal of unused packages.**
- **`pkg pack` makes a package on the board** from an app's `PKG.in`, with the same `PKG` as `apps/pack.py`; signed with `-s`.
  Source packages, and the index of a repository, are `pack.py`'s alone. The package `cc` itself can be made on a
  board, from a directory in its source package that has a `PKG.in` for that (`sdk/tools/build-self.sh`).

## 9. The apps there are

| Package | Needs |
|---|---|
| `files`, `tui`, `tetris`, `cc` | nothing |
| `airfoils`, `mailfilter` | `files` |
| `foil` | `airfoils`, `files` |
| `geom` | `tui`, `airfoils`, `foil`, `files` |
| `vlm` | `geom`, `airfoils`, `foil`, `files` |
| `web` | `tui`, `files` |

- Their launchers find the app from their own path (`.../bin/foil` to `.../apps/foil`), so they work
  in both areas unchanged.
- `airfoils` uses a module of `foil` for its quality report if it is there. It must not list it: that
  would be a circle.
- A native program is a package too: the program in `bin` (five at most), its other files in `apps/<name>`.

## 10. Cost

The times and the stack are of the `pkg` that was in the firmware. As a program it takes 410 KB of PSRAM for itself and about 70 KB of its 1 MB heap for an
install, in the emulator; no board has run it yet.

- **Memory:** nothing while idle. A run holds what `tar x` holds. The parsed `PKG` files come on top, at most 32 packages a run.
- **Measured on a Pico 2 W** (2026-12-25, debug build, plain ext4 card): `tui` (7 KB, 1 file) 1.9 s, `vlm` with
  `foil` and `geom` (160 KB, 39 files) 11 s. With a second SSH session open 199 KB of heap stayed free, the largest
  block 160 KB. Core 0's stack: 3.9 of 8 KB at most.
- **Flash:** none. In the firmware it was 70 KB, with what only it used.

## 11. Tests

Host tests only, but for one short board run at the end (an install, an update and a removal, as root
and as a user): `PKG`'s parser and the signature reader (each with a fuzz target), signatures made by
`ssh-keygen`, versions, order and circles, each refusal, paths
outside §3, a stop after each step of an install, an update and a removal, and each call of the file layer failing
once in them. A power cut in the middle of a write is the file system's to survive (its own tests).

## 12. Build plan

1. **`PKG`, versions, the order, signatures and keys:** pure C, no card (`apps/base/pkg/`). **Written.**
2. **`tar`'s reading loop shared:** `files/tarread.h`, which `tar.c` uses too. **Written.**
3. **`pkg` for archives on the card,** with `pkg key` and `man pkg`. **Written.**
4. **Downloads:** the index, `install <name>`, `update`, `available`. **Written.**
5. **In `apps/`:** a `PKG.in` for each app, and `pack.py`, which makes, signs and lists the packages.
   `install.sh` has gone. **Written.** `cc` and Tetris are packages too, each with a source
   package beside it to build it from; the C library and the compiler are in `cc`'s, which Tetris's names
   (`sdk/LICENCES.md`).
6. **Left:** the `packages` branch, with packages signed by the owner's key; a real download; `cc` and Tetris on a
   Pico Plus 2 W.

## 13. As a program (2027-01-01)

`pkg` is a program in the package `base`, for a Pico Plus 2 W: [apps/base/pkg](../../apps/base/pkg/README.md). The rules above are the same. What is different:

- **One file that needs nothing else:** the C library, zlib and wolfCrypt are in it. What installs the libraries mustn't need them, and after a
  mishap one copied file brings everything back. Programs run from a copy in memory, so `pkg` can replace its own file.
- **Who may do what is SOS's to decide,** call by call, with the rights of whoever started it. `pkg` itself asks only whose name is in `USER`, to say "needs root" before it begins.
- **One at a time per area:** the file `apps/.lock`, mode 0600, open for writing while something changes. SOS gives a file to one writer, and closes it
  when the program ends, however it ends. So a power cut leaves nothing locked.
- **A passphrase is typed on a full screen** of `pkg`'s own, as a program can't keep what is typed elsewhere from showing. Without a terminal there is none.
- **Random bytes for a key** come from `SOS_CALL_RANDOM_KEY`, which gives none if a health check of the generator failed.
- **`pkg build` doesn't start `make`:** `pkg` isn't a program that may run command lines ([program-lines.md](program-lines.md) §3). For a program in C it ends as failed and shows the lines to type.
- **The system's log** has a line on what root installed and removed, and on each key trusted or no longer (`SOS_CALL_LOG`).
- **Gone:** "the built-in comes first" behind a
  program's name, and the refusal of apps in Lua where SOS has none: a program can't know either. A new key without a name is called after its user alone.
