# foil: design

2D airfoil analysis like XFOIL's OPER, in Lua, for SOS on the Pico Plus 2 W (8 MB PSRAM). It
runs on the board (`foil [<airfoil file>]`) and under plain Lua 5.5
on a workstation (`lua foil/foil.lua [<airfoil file>]`).

The numerical code is a port of XFOIL 6.99 (Mark Drela and Harold Youngren, GPL-2.0-or-later):
the same routines, the same constants, the same results. Each file names the Fortran routines it
comes from.

## Status

| Milestone | State |
|---|---|
| 1. Airfoils: NACA 4/5-digit sections, coordinate files, curvature-based paneling | done, matches XFOIL |
| 2. Inviscid OPER: `alfa`, `cl`, `aseq`, `cseq`, Mach (Karman-Tsien), Cp, polar files | done, matches XFOIL |
| 3. Viscous, forced transition: boundary layer, wake, Newton coupling | done, matches XFOIL |
| 4. Free transition (e^N), CL mode, laminar bubbles | done, matches XFOIL |
| 5. Timed on the board | done (below) |
| 6. Polars for vlm: `polars.lua` runs vlm's job file into the airfoil database (geom/DESIGN.md §15) | done |

"Matches XFOIL" means to the last digit XFOIL writes: panel nodes to 7 significant digits, CL
and CM to 4 decimals, CD, CDp and Cp to 5, transition points and boundary layer dumps to
theirs (`foil/tests/foil.lua`, against `foil/tests/xfoil/`). A viscous sequence is matched point by
point, including which points fail to converge (the NACA 4412 at 2 degrees, the E387 at Re
200,000 at -1 and 10): each point starts from the last one's boundary layers, so a sequence
is only reproducible whole.

## Commands

XFOIL's names, with its top level and OPER menu on one prompt. `help` lists them.

- `naca <digits>` makes a section and panels it (160 nodes). `load <file|name>` reads a
  coordinate file, else the airfoil of that name from the shared database
  ([airfoils/DESIGN.md](../airfoils/DESIGN.md)), else a NACA section for `naca<digits>`, and
  panels it, unlike XFOIL, which uses a file's points as given: at 160 nodes, and at 240 when a
  panel corner is still over XFOIL's 40 degrees (warning if it still is). `pane [<n>]` repanels
  by curvature. `cadd [<deg> [<x1> <x2>]]` adds points to the coordinates at their corners over
  deg (XFOIL's default, half the largest), as XFOIL's GDES CADD, then repanels: a hand tool, for
  measured over the UIUC files it makes the paneled corners worse more often than better.
- `alfa`, `cl`, `aseq`, `cseq` solve; `mach` and `xycm` set the flow and moment point.
- `pacc <file>` adds each point to a polar file in XFOIL's layout; `cpwr [<file>]` writes Cp.
- `visc [<Re>]` turns the viscous solution on or off; `re`, `ncrit`, `xtr <top> <bottom>` (XFOIL's
  VPAR) set it up; `iter` sets the Newton iterations (20; sequences get 25, as in XFOIL); `init`
  restarts the boundary layers; `dump [<file>]` writes the boundary layer as XFOIL's DUMP.
  Each iteration is reported as XFOIL does. A point that does not converge is reported and left
  out of the polar, and a sequence stops after 4 in a row, as in XFOIL. Flow settings can't
  change while a polar is open.

The first solve after a new airfoil sets up the panel solution: one LU factorization of an
(n+1) by (n+1) matrix, which on the board takes most of the time (about 13 s at 160 nodes with
the current firmware). Every angle after that is O(n): instant.

A viscous solution adds, once per airfoil, the wake and the source influence matrix (QDCALC:
n+nw back substitutions, nw = 23 at 160 nodes), and per Newton iteration the system build
(SETBL) and the block solve (BLSOLV). On a workstation at 160 nodes these take 0.24 s, then
27 and 41 ms per iteration, 5 to 8 iterations a point from a warm start. BLSOLV does about
1.9 million multiply-adds per iteration (VACCEL drops the small ones), so on the board, at
about 5 µs each without the Ctrl-C hook, roughly 10 s an iteration, and a point a minute or
two.

Measured on dev-3 (Pico Plus 2 W, PSRAM, SOS 639c60f0, `lua -p -m 4M`, 2026-12-20), E387 at
Re 200k, Ncrit 9, 160 nodes, `aseq 0 4 0.5`; the board was in use for other testing at the same
time, so these are upper bounds:

| | Workstation | dev-3 |
|---|---|---|
| a Newton iteration, with its report (build + block solve) | about 0.1 s | 15 to 18 s (build 10 to 14, solve 4.7) |
| the first point, 7 iterations (with the wake and QDCALC) | 0.9 s | 141 s |
| a point from a warm start, 4 or 5 iterations | 0.4 s | 54 to 68 s |
| a polar, 0° to stall and down (35 to 60 points and the failures) | 35 to 60 s | about 1 to 1.5 hours |

A point that fails costs its 25 iterations, about 7 minutes on the board; past stall these
dominate. So a configuration's ten polars are a night's work on the board and 8 minutes on a
workstation: compute them there and copy them into the board's database (geom/DESIGN.md §15,
the checksum makes this safe). Building the Newton system (SETBL), not solving it, is the
larger part on the board, the reverse of the workstation.

## The files

| File | What it holds | XFOIL source | `sos.*` |
|---|---|---|---|
| `foil.lua` | the launcher | | `sos.input` |
| `cli.lua` | the commands and their output | xfoil.f, xoper.f menus | none |
| `spline.lua` | cubic splines | spline.f | none |
| `naca.lua` | NACA sections | naca.f | none |
| `refine.lua` | points added at the corners of coordinates (CADD) | xgdes.f, xgeom.f (AREFINE) | none |
| `panel.lua` | coordinate files, paneling, normals, panel angles, TE geometry | xfoil.f, xgeom.f, xpanel.f, xgdes.f | none |
| `inviscid.lua` | the linear-vorticity panel method, CL/CM/CDp, Cp | xpanel.f, xoper.f, xfoil.f | none |
| `viscous.lua` | the wake, the source influence matrix, BL marching, the Newton system and its solve, CD | xpanel.f, xbl.f, xsolve.f, xoper.f | none |
| `blsys.lua` | the boundary layer equations and correlations, e^N transition | xblsys.f | none |
| `la.lua` | dense LU factorization and solve, the row operation of the block solver | xsolve.f | none |
| `../files/fs.lua` | file reading and writing, the clock, for all the apps | | `sos.uptime` |
| `polars.lua` | a job file of polars (vlm's `polars` writes it) run into the airfoil database: 0° up, then down, in 0.5° steps, each polar with its airfoil's checksum | | none |

Tests: `lua foil/tests/foil.lua` from the top directory; `polars.lua` in `lua vlm/tests/cases.lua`.

## Rules for the board

Measured on the board (`foil/bench/`), and what they mean for this code:

- **No allocation in loops that run per node or per iteration.** A small table costs about 130
  µs, as much as 200 multiplies, and the garbage it makes pushes a large script to its memory
  limit. Arrays are made once, at their full size (`la.vector`, `la.matrix`, `table.create`).
  The boundary layer stations and Newton blocks are tables made once and reused; one viscous
  point makes about 90 KB of garbage.
- **Few, large functions in the hot code.** A Lua function call costs 2 to 7 µs on the board
  (measured on dev-3 with the hook fix, `opbench.lua`), a float multiply-add 1 µs.
- **Powers written out:** `x * math.sqrt(x)` rather than `x^1.5` (12 µs against about 4).
- **Dense matrix work only in `la.lua`,** whose functions are SOS's `sos.la` (in C) where the
  firmware has it, and the same arithmetic in Lua otherwise: the same bits either way, checked
  by running the tests under a Lua with `sos.la` (SOS's `src/lua/lua_la.c`). That covers the LU
  and solves, the block solver's row operations, and the build's row assembly.
- **The Newton system's matrices in single precision** where `sos.la` has `floats`: DIJ and the
  block solver's VM rows (`la.big`, `la.bigrow`). The board has no hardware for doubles (each
  operation costs about a hundred cycles in the DCP's routines, so C was only 1.5 times faster
  than Lua on them) but has a single-precision unit, and floats halve the memory. Newton's
  method forgives an inexact Jacobian: the converged answer comes from the residuals, still in
  doubles. DIJ also enters the residuals, so it is computed in double and only stored in
  single; the vectors the VM rows are assembled from are single too. Columns of VM are read
  with `la.getcol`, one call for a column: an element of a `floats` row read from Lua costs a
  metamethod (13 to 25 µs on the board). Against the all-double solution, over the 4412 and
  E387 polars: CL, CD, CDp and CM within 2.7e-6 relative, transition within 1.6e-5, the same
  points converging, in the same number of iterations but for one or two more at three points
  of twenty. The panel system stays double:
  in single it moved CD by 4e-5 and transition by 3e-4. The tests run all three ways (no
  `sos.la`; `sos.la` in single; `FOIL_SINGLE = ""` for `sos.la` in double), and in single only
  the transition's station index (to 0.001 of a station) and the last iteration's rms may
  differ from XFOIL's digits.
- **Shallow code: at most 12 nested levels** (blocks, operator precedence levels and
  parentheses, and one per target of a multiple assignment that isn't a `local`). SOS gives
  Lua 20 nested C levels (`LUAI_MAXCCALLS`, for core 1's 32 KB stack), the parser spends one
  per level, and `require` from `cli.lua` already takes several: a deeper file fails to load
  with "C stack overflow". Name subexpressions as locals, or move a rare branch into a
  function. To check, build Lua from the SOS tree with `-DLUAI_MAXCCALLS=20` and run
  `foil.lua` with it.
- **Memory:** the influence matrix is (n+1)² numbers at 9 bytes each, 233 KB at 160 nodes. With
  the viscous solution (the source influence matrix, (n+nw)², and the Newton system, 3 rows of
  n+nw per station) the live set is 1.7 MB at 160 nodes, hence `lua -p -m 4M`.

## Installing on a board

`./install.sh [<user>@]<host>` (README.md) puts foil in the user's `~/apps/foil` with the launchers
`foil` and `foil-polars` in `~/bin`.
