# sos-apps

Applications for SOS, written in Lua, under GPL-3.0-or-later ([LICENSE](LICENSE)). They run on
the board, and their logic also runs under plain Lua 5.5 on a workstation, so it can be tested
without a board.

## Installing on a board

```
./install.sh [<user>@]<host>         # over SFTP, as an ordinary user; again to update
```

puts the programs in that user's `~/apps` and a launcher for each in `~/bin`, so its name starts it
(SOS's docs/lua.md, "Running by name"): `geom`, `foil`, `foil-polars`, `vlm`, `airfoil-list`,
`airfoil-import`, `airfoil-seed`, `mailfilter`, `web`. The airfoil database is the user's `~/airfoils`. Nothing of root's
is needed.

**Airfoils:** `airfoil-seed` fills the database with UIUC's 1,600 airfoils, on the board itself: it
fetches their archive, unpacks it and imports it, in about 6 minutes. `airfoil-import <file or
directory>` adds others. The seed doesn't measure the entries for the quality report, which would take
half an hour more: `airfoil-import` without `--quick` on the same files does.

**SOS:** the programs use Lua's `io` and `os` and LuaFileSystem's `lfs`, so they need an SOS that has
them (sos #1765); on an older one each says so, and `install.sh` stops. On a workstation LuaFileSystem is used if it is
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
lua tests/geom.lua                   # its tests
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
lua tests/fileio.lua                  # its tests
```

## tui: full-screen widgets

Forms, lists and prompts for full-screen programs, over SOS's `sos.screen` on the board and over
ANSI sequences on a workstation. [tui/README.md](tui/README.md) has the calls.

```
lua tui/demo.lua                     # a small wing editor, on a workstation
lua tests/tui.lua                    # its tests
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
lua tests/foil.lua                   # its tests, against XFOIL's results in tests/xfoil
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
lua tests/vlm.lua                    # its tests, against AVL's results in tests/avl (2 minutes)
lua tests/modes.lua                  # mass and run case files, eigenmodes, against AVL's
lua tests/fromgeom.lua               # geom configurations as AVL input
lua tests/cases.lua                  # run cases, results, polars
vlm [<file>]                         # on the board
```

## mailfilter: mail into folders, by rules

Moves the messages of an account's INBOX into folders by the rules in `~/mailrules.lua`; without
`--apply` it only says what it would move. It needs an SOS with `sos.mail` (sos #1645). [mailfilter/README.md](mailfilter/README.md) has the rules,
[mailfilter/DESIGN.md](mailfilter/DESIGN.md) how it works with SOS.

```
lua tests/mailfilter.lua             # its tests
mailfilter <account>                 # on the board
```

## web: a text browser

Pages over HTTPS as text, in the manner of lynx: links, headings, forms, find, history; no pictures,
scripts or cookies. It needs a Pico Plus 2 W. [web/README.md](web/README.md) has the keys, what to
expect of it and how it works.

```
lua web/web.lua [<address or file>]  # on a workstation (curl makes the requests)
lua tests/web.lua                    # its tests
web [<address or file>]              # on the board; web -d <address> prints the page as text
```

## bench: what a 2D airfoil solver would cost on the board

Three scripts that run as they are on a workstation and on SOS, to size a 2D airfoil solver:

| Script | Measures |
|---|---|
| `bench/lu.lua [<n>...]` | dense LU factorization and solve; estimates for XFOIL-sized problems |
| `bench/fp.lua [<iterations>]` | exp, log, sqrt, x^y, atan2 and the rest: speed, and results against the workstation's |
| `bench/gc.lua [<live MB> [<calls>]]` | what allocating in an inner loop costs with large matrices alive |

On the board, with the state in PSRAM: `lua -p -m 4M /apps/bench/lu.lua 100 160 200`.

`lua tests/launch.lua` tests the launchers against a stand-in for SOS, `lua tests/install.lua`
`install.sh`.
