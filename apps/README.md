# apps: applications for SOS

A directory for each, whatever it is written in, under GPL-3.0-or-later ([LICENSE](../LICENSE)). An app's directory
has all that is its own: the program, `bin/` with the launchers that start it by name, `tests/` with their data,
`examples/`. `tests/` here has only what tests all of them.

| App | |
|---|---|
| [`web/`](web/README.md) | a text browser |
| [`geom/`](geom/DESIGN.md), [`foil/`](foil/DESIGN.md), [`vlm/`](vlm/DESIGN.md), [`airfoils/`](airfoils/DESIGN.md) | an aircraft's geometry, 2D airfoil analysis, vortex-lattice analysis, the airfoils they share |
| [`mailfilter/`](mailfilter/README.md) | mail into folders, by rules |
| [`vpnconf/`](vpnconf/README.md) | a WireGuard file from what a VPN provider gives |
| [`mail/`](mail/README.md) | mail as a program, `pmail` ([design](../docs/design/mail-program.md)). In C, for a Pico Plus 2 W |
| [`irc/`](irc/README.md) | a small IRC client, `irc`. In C, for a Pico Plus 2 W |
| `tetris/`, `cc/` | Tetris; the C compiler's command. In C, built with [`sdk/`](../sdk/README.md), for a Pico Plus 2 W |
| [`tui/`](tui/README.md), `files/` | modules the others use: full-screen widgets, files |

The apps in Lua run on the board, and their logic also under plain Lua 5.5 on a workstation, so it can be tested
without a board: `just test-apps`. Commands below are typed in this directory. `just test-sdk` tests those in C.

## Installing on a board

Each app is a package ([SOS's files.md](../docs/files.md#packages)). From the repository, on the board:

```
pkg install web vlm                  # as a user: for them alone; as root: for everyone
```

From here, without it: make the packages, copy them, and install them from the card.

```
just packages                        # all of them, in out/; it says where. Or ./pack.py files tui web, without a build
scp out/files-1.0.0.tgz out/tui-1.0.0.tgz out/web-1.0.0.tgz <user>@<host>:
pkg install --unsigned files-1.0.0.tgz tui-1.0.0.tgz web-1.0.0.tgz     # on the board: each unsigned one named
```

Their programs are `geom`, `foil`, `foil-polars`, `vlm`, `airfoil-list`, `airfoil-import`, `airfoil-seed`, `mailfilter`, `vpnconf`,
`web`, `tetris`, `pmail`, `irc` and `cc`. The airfoil database is the user's `~/airfoils`. **Installed before by `install.sh`?** The files
in `~/apps` and `~/bin` are no package's: the first `pkg install` needs `-f` to replace them.

## Packages

`PKG.in` in an app's directory says what its package is: name, version, what it needs, which files. `./pack.py` makes them
(`./pack.py --help` has the format). Its tests are `tests/pkg-packed.sh`, with SOS's host tests.

On a board, `pkg pack <directory>` makes one from the same `PKG.in`, signed with `-s <key>`; `pkg build <directory>` runs `make <name>`
there first, for a program in C (`man pkg`).

`just packages` builds Tetris, `pmail`, `irc` and `cc` first, makes all the packages, and ends with the new ones and their directory:

| | |
|---|---|
| `just packages` | not signed, in `apps/out`, in place of the ones there: to try |
| `just packages <key> <directory>` | signed, beside the ones there: to publish |

**To publish:** the repository is the branch `packages`, which has only the archives and their `index`. These start at
the repository's top, up to date and with everything committed.

```
ssh-keygen -t ed25519 -C '<name>' -f ~/.ssh/sos-packages     # once: a key for this alone, with a passphrase
git worktree add --orphan -b packages ../sos-packages        # once; on another computer: git worktree add ../sos-packages packages

ssh-add ~/.ssh/sos-packages                                  # or the passphrase is asked for each package
just packages ~/.ssh/sos-packages ../sos-packages
cd ../sos-packages
git add . && git commit -m "Packages" && git push -u origin packages
```

On each board, once, as root, with the `.pub` file copied there; then anyone installs by name:

```
pkg key add sos-packages.pub
pkg install web
```

- **Only what is committed** goes in, and nothing with a path of your computer in it.
- **Raise the version** in `PKG.in` for every change. A published archive is never changed: `pack.py` refuses.
- **Leave the old archives there:** a board that has just read the old index still finds them.

**Airfoils:** `airfoil-seed` fills the database with UIUC's 1,600 airfoils, on the board itself: it
fetches their archive, unpacks it and imports it, in about 6 minutes. `airfoil-import <file or
directory>` adds others. The seed doesn't measure the entries for the quality report, which would take
half an hour more: `airfoil-import` without `--quick` on the same files does.

**SOS:** the programs use Lua's `io` and `os` and LuaFileSystem's `lfs`, so they need an SOS that has
them (sos #1765); on an older one each says so. On a workstation LuaFileSystem is used if it is
installed, else the shell.

**PSRAM:** all but `airfoil-list`, `airfoil-seed` and `mailfilter` keep their state in PSRAM: their launchers' first
line says so (`#!/sys/bin/lua -p -m 4M`), so the board must have it (a Pico Plus 2 W), and an SOS
whose `#!` line takes `-p` and `-m`; an older one refuses them as an unknown interpreter.

## geom: the geometry of an aircraft

A full-screen editor of a configuration's shape: lifting surfaces made of panels placed by span,
sweep, dihedral and twist, attached to one another, with their airfoils, controls and reference
values, and the stations, figures, checks and vlm's lattice size shown as you type; and its run
cases (speed or mass, air, CG, what is trimmed, sweeps), which vlm solves.
[geom/DESIGN.md](geom/DESIGN.md) has the model, the file and the editor.

```
lua geom/geom.lua [<file.json>]      # on a workstation
lua geom/tests/geom.lua                   # its tests
geom [<file>]                        # on the board
```

`geom/examples/fw1.json` is a sample: a flying wing with winglets and elevons (E387 to SD7037).

**In 3D, in a browser:** `w` in the editor writes the configuration as a page, on the board to
`~/public_html/<configuration>.html`. With SOS's web server on (root: `httpd start`, again after a
reboot), open `http://<board>/~<user>/<configuration>.html`; after a change, `w` and reload. The page
needs nothing from the internet. Anyone on the network can open it.

## files: files and directories

What the apps share for reading, writing and replacing files and for directories. A write that didn't
fit on the card is always an error.

```
lua files/tests/fileio.lua                  # its tests
```

## tui: full-screen widgets

Forms, lists and prompts for full-screen programs, over SOS's `sos.screen` on the board and over
ANSI sequences on a workstation. [tui/README.md](tui/README.md) has the calls.

```
lua tui/demo.lua                     # a small wing editor, on a workstation
lua tui/tests/tui.lua                    # its tests
```

## foil: 2D airfoil analysis

An XFOIL-like OPER: NACA sections and coordinate files, curvature-based paneling, the inviscid
panel method (`alfa`, `cl`, sequences, Mach, Cp, polar files) and the viscous solution (integral
boundary layer with e^N or forced transition, Newton-coupled, drag), ported from XFOIL 6.99 and
matching its results. `foil/polars.lua` computes the airfoil polars vlm asks for (a job file) into
the airfoil database. [foil/DESIGN.md](foil/DESIGN.md) has the commands, the files, the status
and the install steps.

```
lua foil/foil.lua [<airfoil file>]   # on a workstation
lua foil/tests/foil.lua                   # its tests, against XFOIL's results in foil/tests/xfoil
foil [<airfoil>]                     # on the board
```

## vlm: vortex-lattice analysis of a whole aircraft

An AVL-like OPER for AVL's `.avl` configurations: forces and span loading, trim by controls,
stability and control derivatives, hinge moments, bodies, neutral point, profile drag from CL-CD
polars, mass files and the flight modes (eigenmodes). Ported from AVL 3.52 and matching its
results to the last bit, but for a few whose last bits differ. It also reads geom's configurations, solves
their run cases with each strip's profile drag from foil's polars, and stores the results. [vlm/DESIGN.md](vlm/DESIGN.md) has the
commands, the files, the status and the install steps.

```
lua vlm/vlm.lua [<file.avl>]         # on a workstation
lua vlm/tests/vlm.lua                    # its tests, against AVL's results in vlm/tests/avl (2 minutes)
lua vlm/tests/modes.lua                  # mass and run case files, eigenmodes, against AVL's
lua vlm/tests/fromgeom.lua               # geom configurations as AVL input
lua vlm/tests/cases.lua                  # run cases, results, polars
vlm [<file>]                         # on the board
```

## mailfilter: mail into folders, by rules

Moves the messages of an account's INBOX into folders by the rules in `~/mailrules.lua`; without
`--apply` it only says what it would move. It needs an SOS with `sos.mail` (sos #1645): a Pico Plus 2 W's. [mailfilter/README.md](mailfilter/README.md) has the rules,
[mailfilter/DESIGN.md](mailfilter/DESIGN.md) how it works with SOS.

```
lua mailfilter/tests/mailfilter.lua             # its tests
mailfilter <account>                 # on the board
```

## web: a text browser

Pages over HTTPS as text, in the manner of lynx: links, headings, forms, find, history; no pictures,
scripts or cookies. It needs a Pico Plus 2 W. [web/README.md](web/README.md) has the keys, what to
expect of it and how it works.

```
lua web/web.lua [<address or file>]  # on a workstation (curl makes the requests)
lua web/tests/web.lua                    # its tests
web [<address or file>]              # on the board; web -d <address> prints the page as text
```

## bench: what a 2D airfoil solver would cost on the board

Three scripts that run as they are on a workstation and on SOS, to size a 2D airfoil solver:

| Script | Measures |
|---|---|
| `foil/bench/lu.lua [<n>...]` | dense LU factorization and solve; estimates for XFOIL-sized problems |
| `foil/bench/fp.lua [<iterations>]` | exp, log, sqrt, x^y, atan2 and the rest: speed, and results against the workstation's |
| `foil/bench/gc.lua [<live MB> [<calls>]]` | what allocating in an inner loop costs with large matrices alive |

On the board, with the state in PSRAM: `lua -p -m 4M /apps/foil/bench/lu.lua 100 160 200`.

`lua tests/launch.lua` tests the launchers against a stand-in for SOS.

## tetris, mail, irc and cc: in C

[tetris/README.md](tetris/README.md), [mail/README.md](mail/README.md), [irc/README.md](irc/README.md) and [cc/README.md](cc/README.md) say how each is used and
built, on the board and on a PC. `just packages` builds them; `pack.py` alone leaves them out until they are built.

**Their source packages**, `<name>-<version>-source.tgz`, are made beside them, to be published with them: the licences ask
for it. `tetris`'s has Tetris alone; `mail`'s and `irc`'s have all of their program, to build it on the board with `make`; `cc`'s has the compiler, the C library and the scripts, and builds without a download; its directory `board` is for `pkg build` on a board.
`pkg` doesn't install them. A change in `sdk/` needs a new version of `cc` before a new Tetris, pmail or irc can be packed.
