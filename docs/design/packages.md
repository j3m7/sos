# Packages: design note

Status (2026-12-25): **proposed, nothing built.** `pkg` installs, lists and removes apps that come
as one tar file each, and checks what they need. It builds on [archives.md](archives.md) (`tar`,
`files/extract.h`) and [run-by-name.md](run-by-name.md) §7, which left an `app install` for later.

## 1. The problem

- An app of several files is a directory in `apps` and a launcher in `bin`. Today a script on a
  workstation copies them over SFTP, all apps at once, into one user's home.
- Apps use each other's modules (`geom` needs `tui`; `foil` needs `airfoils`), and nothing says so
  until a `require` fails.
- Nothing records which version is installed, or which files to remove.

## 2. Decisions

All are recommendations until the user takes them.

| # | Question | Recommended |
|---|---|---|
| 1 | Where needed packages come from | The archives named, and the directory they are in. No downloads in the first version (§6) |
| 2 | Who installs where | Root's shell: the system, `/var`. A user's shell: their own home. No option for it (§4) |
| 3 | May a user's package use a system one | No: each area is complete in itself (§4) |
| 4 | Version rules | "At least this version" only; one version of a package per area (§3) |
| 5 | Scripts run at install or removal | None, ever |
| 6 | What `pkg` is written in | C, in the firmware: root's Lua scripts run as "nobody", so a Lua `pkg` couldn't write `/var` |

## 3. The package

A `.tar` or `.tgz` named `<name>-<version>.tgz`, laid out as it lands:

```text
apps/foil/PKG          what it is: the archive's first entry
apps/foil/foil.lua     the app and its modules
bin/foil               its launchers
man/foil.txt           its manual pages (system installs only: man reads /var/man)
```

So `tar tf` shows what a package holds, and any tar makes one. `PKG` is text, a key a line:

```text
name: foil
version: 1.2.0
about: 2D airfoil analysis
needs: airfoils >= 1.0.0, tui
bin: foil foil-polars
man: foil
board: psram
```

- **`name`:** `a-z`, `0-9` and `-`, at most 32 bytes. **`version`:** one to three numbers with dots,
  compared as numbers. Both are required; the rest are optional.
- **`needs`:** names, each with `>= <version>` or without.
- **`board: psram`:** refused on a board without PSRAM.
- An unknown key is refused, so an older SOS doesn't half understand a newer package.
- **`PKG` comes first,** so everything in §5's first step is known before the app's files are read.
- **Only these paths:** `apps/<name>/...`, and the `bin/` and `man/` files that `PKG` names. Anything
  else, a link included, refuses the whole package.

## 4. Where it goes

| Shell | Apps | Launchers | Pages |
|---|---|---|---|
| root | `/var/apps/<name>` | `/var/bin` | `/var/man` |
| a user | `~/apps/<name>` | `~/bin` | none, said once |

- **Only root installs, updates or removes a system package.** The file layer enforces it as well:
  those directories are root's, 0755.
- **An area is complete in itself.** Apps find modules beside them (`../airfoils`), so what a
  package needs must be in the same area. A user may install a second copy of a system package. It
  costs card space, and root's removals can't break a user's app.
- **`apps/<name>/PKG` is the record.** The installed packages are the directories in `apps` that have
  one; there is no database to disagree with the card.
- **Modes are `pkg`'s, not the archive's:** directories and launchers 0755, files 0644, owned by
  whoever installs. Root's Lua apps run as "nobody" and must be able to read them.
- An app keeps no data in its own directory: an update or removal deletes it.

## 5. The commands

```text
pkg install [-f] <archive>...    install or update
pkg remove <name>...
pkg list                         this shell's area, then the system's
pkg info <name>|<archive>        PKG, and for an archive what is missing
```

**Install:**

1. **Check, changing nothing.** Read each `PKG`. For a need that isn't met, look for
   `<need>-<version>.tgz` beside the archive and take the highest version. Put them in order, needs first.
   Refuse, with every reason at once: a need not met, a circle, an update that an installed package's
   `needs` doesn't allow, a `bin` name that is a built-in's, or that another package or file has.
   An older version, or the same one, needs `-f`.
2. **Unpack** into `apps/.new`, private to whoever installs, with `files/extract.h`.
3. **Put in place** by renames: the old `apps/<name>` to `apps/.old`, the new one in, then the pages,
   then the launchers. Delete `.old`.

- An error or Ctrl-C before step 3 leaves what was installed as it was.
- A power cut in step 3 can leave the app missing or the launchers old. The next `pkg` command that
  changes the area sees `.old` or `.new` and finishes or undoes it before anything else.
- With several packages each is put in place before the next is unpacked, so a stop leaves whole
  packages.
- The last line names the programs added and their kind (`foil (lua)`). A shell script that root
  starts by name runs as root; a Lua app doesn't. So the kind matters to root.

**Remove:** refused while an installed package needs it. Launchers go first, then pages, then the
directory. What it needed stays.

## 6. What it doesn't do

- **No downloads.** `fetch` gets an archive. An index at a URL can come later without changing the
  package: it would only find archives for step 1.
- **No signatures.** Root decides what to trust, as with `tar xf` today. They belong with downloads.
- **No upper version limits, alternatives, or removal of unused packages.**
- **No `pkg pack` on the board** at first: a script in `sos-apps` makes the archives.

## 7. The apps there are

| Package | Needs |
|---|---|
| `tui`, `airfoils`, `mailfilter` | nothing |
| `foil` | `airfoils` |
| `geom` | `tui`, `airfoils`, `foil` |
| `vlm` | `geom`, `airfoils`, `foil` |
| `web` | `tui` |

- Their launchers find the app from their own path (`.../bin/foil` to `.../apps/foil`), so they work
  in both areas unchanged.
- `airfoils` uses a module of `foil` for its quality report if it is there. It must not list it: that
  would be a circle.
- A native program is a package too: the program in `bin`, its other files in `apps/<name>`.

## 8. Cost

- **Memory:** nothing while idle. A run holds what `tar x` holds, and takes the same one-at-a-time turn
  (`files/bigjob.h`). The parsed `PKG` files come on top, at most 32 packages a run.
- **Flash:** to be measured. The unpacking is there already.

## 9. Tests

Host tests only, but for one short board run at the end (an install, an update and a removal, as root
and as a user): `PKG`'s parser (and a fuzz target), versions, order and circles, each refusal, paths
outside §3, and a cut after each write of step 3 for one small package.

## 10. Build plan

1. **`PKG`, versions and the order:** pure C, no card. Can start at once.
2. **`tar`'s reading loop shared:** today it is inside `tar.c`'s job. After the changes to
   `files/extract.c` now in work.
3. **`pkg` itself,** with `man pkg`.
4. **In `sos-apps`:** a `PKG` for each app and the script that packs them; `install.sh` goes.
