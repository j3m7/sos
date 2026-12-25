# vlm: design

Vortex-lattice analysis of a whole aircraft like AVL's OPER, in Lua, for SOS on the Pico Plus 2 W,
meant first for flying wings at low Reynolds numbers. It reads AVL's `.avl` files and runs under
plain Lua 5.5 on a workstation (`lua vlm/vlm.lua [<file.avl>]`) and on the board
(`vlm [<file.avl>]`).

The numerical code is a port of AVL 3.52 (Mark Drela and Harold Youngren, GPL-2.0-or-later): the
same routines, the same constants, the same order of operations, so the same results to the last
bit on a workstation. Each file names the Fortran routines it comes from.

## Status

| Milestone | State |
|---|---|
| 1. Reading `.avl` files: surfaces, sections, NACA/AIRFOIL/AFIL camber, CLAF, controls, design variables, CDCL, symmetry, YDUPLICATE, SCALE/TRANSLATE/ANGLE, NOWAKE/NOALBE/NOLOAD, COMPONENT, CORE | done |
| 2. The lattice, the normalwash system, forces (near field and Trefftz plane), strip and surface forces, profile drag from CDCL | done, matches AVL |
| 3. Run cases: alpha, beta, rates and controls set directly or by CL, CY and moments (trim); Mach | done, matches AVL |
| 4. Stability derivatives, control and design derivatives, neutral point, spiral parameter | done, matches AVL |
| 5. On the board: the big matrices in `sos.la` floats, LU, solves and products in C; up to about 700 vortices | done, to 1e-3 of AVL |
| 6. Profile drag from foil's polars, strip by strip at each strip's Reynolds number (geom/DESIGN.md §15) | done, against made-up polars of known numbers |
| 7. geom configurations (geom/DESIGN.md): the AVL input written from them, their run cases and results | done; the written files match AVL |
| 8. Control hinge moments | done, matches AVL |
| 9. Bodies (BODY, BFIL): their sources and doublets, their effect on the surfaces, their forces | done, matches AVL |
| 10. Mass files, run case files, trim setups (C1, C2), eigenmodes (MODE) | done, matches AVL |

"Matches AVL" means every number of AVL's machine-readable output (total forces, stability
derivatives, strip forces, hinge moments, body forces, at 16 digits) the same to the last bit, over
27 cases built from AVL's own examples and models made for the tests (`vlm/tests/vlm.lua`, against
`vlm/tests/avl/`; its README lists what they cover). In four more, a few numbers differ in their last
one or two bits, by one arctangent in some 400: Lua's `math.atan` is C's `atan2(x, 1)`, which
rounds differently from the `atan` AVL uses, and turns a vortex's normal by the last bit. (Checked:
an AVL built with `ATAN2(x,1.0)` there gives vlm's bits in all four.) Two more examples of about 1,500 vortices (`b737`, `d81t`) match too but are
too slow for the tests.

The eigenmodes are compared at 17 digits with an AVL that writes them so (`vlm/tests/modes.lua`,
`vlm/tests/avl/modes.patch`): in 10 of 12 run cases, over six cases on five configurations, the system
matrix, the eigenvalues and the eigenvectors are the same to the last bit. The other two are `bd`'s,
by the arctangent above: eigenvalues to 7.4e-15 of their size, eigenvectors to 3.7e-15 once turned
and scaled alike (an eigenvector's phase and length are free, and there rounding sets them, so that
the printed vectors differ in the third digit).

Not ported: the bodies' velocity in the strips' forces (`LNFLD_WV`, off by default), writing run
case files, the root locus plot and time histories, the approximate system matrix (MODE's
unlisted `C`, from Etkin), the hinge moments in the mass file's units, the trailing-leg forces (AVL's `LTRFORCE`, off by default), the
geometry and Cp plots, body-axis derivatives, the design-variable command (`DE`).

## Commands

AVL's OPER on one prompt, with `load`. `help` lists them.

| Command | Does |
|---|---|
| `load <file>` | read a configuration; airfoil files (AFIL) are looked for as named, then beside the file |
| `<var> <con> <value>` | set a variable by a constraint, as AVL: `a a 5`, `a c 0.5`, `d1 pm 0`, `b b 3`, `r r 0.05` |
| `<var> <value>` | the variable held at the value: `a 5`, `d2 -3` |
| `case` | the run case's constraints, Mach, reference point and CD0 |
| `mach <M>`, `ref <x> <y> <z>`, `cd0 <CD>` | run case settings (from the file at load) |
| `x` | solve; with any variable set by a force or moment, AVL's Newton iterations are listed |
| `ft`, `st`, `fs`, `hm`, `fb` `[<file>]` | total forces, stability derivatives, strip forces, control hinge moments, body forces: AVL's screen layout, or to a file in its machine-readable layout (MRF) |

Mass and motion (`flight.lua`, loaded at the first of them). A speed, a mass and inertias are
needed for the eigenmodes:

| Command | Does |
|---|---|
| `mass <file>`, `msho` | read a mass file: units, gravity, air density, mass, CG, inertias, and the apparent masses of the surfaces; show them again |
| `mset [<n>]` | put them in the run case (in run case n; 0: in all) |
| `case <file>` | read AVL's run cases (a name ending in `.run`, or any name when the configuration isn't geom's); a number alone (`3`) takes that run case |
| `m [<key> <value>]` | the run case's parameters by AVL's M menu's keys, or one set: `m v 12`, `m b 20`, `m ixx 0.05` |
| `c1 [<key> <value> ...]` | AVL's C1, level or banked flight: `c1 b 20 c 0.7` finds the speed from the mass and CL (or with `v`, the CL), the turn's radius and rates, and sets the constraints |
| `c2 [<key> <value> ...]` | AVL's C2, a steady pull-up: `c2 c 0.5 l 3` |
| `n [<n>]` | MODE's N: solves the run case (run case n; 0: all) and lists its eigenmodes |
| `s [<file>]` | the system matrix, in the usual axes (x forward, z down) |
| `w <file>` | the eigenvalues, in AVL's file layout |

A usual session: `load bd.avl`, `mass bd.mass`, `case bd.run`, `mset 0`, `n 0`.

With a geom configuration (`load fw1.json`, geom/DESIGN.md), and its run cases (§13 there):

| Command | Does |
|---|---|
| `cases` | the cases, their speed or mass, points, and results: `none`, `partial k/n`, `done n`, `stale` |
| `run <case>` / `run all` `[again]` | solves every point not yet stored, each appended to `fw1.results/<case>.json` as it is solved (§14 there); `again` starts afresh |
| `case <name>` | takes a case's settings (speed, air, CG, constraints, its sweep's first point) for `x`, which then solves it with its profile drag and prints the speed, Re range, static margin |
| `polars [<job>]` | the airfoil polars the cases need (airfoil, Re, Ncrit, Mach), which the database lacks, and a job file for foil (`fw1.polars`); a point with a mass and no CL constraint is solved once without profile drag for its CL |
| `wavl <file>` | the AVL file vlm made from the configuration, for AVL |

Variables: `a` alpha, `b` beta, `r` `p` `y` roll, pitch and yaw rates (pb/2V, qc/2V, rb/2V),
`d<n>` control n. Constraints: the same letters, `c` CL, `s` CY, `rm` `pm` `ym` the roll, pitch
and yaw moments, `d<n>` control n's deflection. Axes are AVL's default, standard stability axes
(X forward, Z down for moments).

## The files

| File | What it holds | AVL source |
|---|---|---|
| `vlm.lua` | the launcher | |
| `cli.lua` | the commands | avl.f, aoper.f menus |
| `avlfile.lua` | the `.avl` reader, airfoil camber lines, NACA sections, the splines it needs | ainput.f, airutil.f, sgutil.f, spline.f |
| `lattice.lua` | spacing, strips and vortices of each surface, YDUPLICATE, normals and their control and design derivatives | amake.f, sgutil.f, aero.f (ENCALC) |
| `solve.lua` | horseshoe vortex velocities (with the 3.52 core model), the normalwash system and its LU (LAPACK's order of operations, or `sos.la` on the board), unit solutions, circulations and velocities | aic.f, asetup.f, LAPACK DGETRF/DGETRS |
| `aero.lua` | strip, surface and total forces, profile drag, the Trefftz plane | aero.f, atpforc.f |
| `body.lua` | bodies: nodes, source and doublet strengths, velocities, forces | amake.f (MAKEBODY, BDUPL), aic.f (SRDSET, VSRD, SRDVELC), aero.f (BDFORC) |
| `flight.lua` | the commands for mass and motion | avl.f, aoper.f, atrim.f, amode.f menus |
| `mass.lua` | mass files, apparent masses, run case parameters and files, trim setups | amass.f, avl.f (RUNGET, RUNINI), atrim.f (TRMSET) |
| `mode.lua` | the linear system of a solved run case, its eigenmodes, their layouts | amode.f (SYSMAT, SYSSHO, EIGSOL, EIGLST, EIGOUT), autil.f |
| `eispack.lua` | eigenvalues and eigenvectors of a real matrix | EISPACK's RG (BALANC, ELMHES, ELTRAN, HQR2, BALBAK) |
| `oper.lua` | run cases, the Newton solve for constraints, stability derivatives | aoper.f, avl.f, aoutput.f |
| `output.lua` | AVL's screen and machine-readable layouts | aoutput.f, aoutmrf.f |
| `../files/fs.lua` | file reading and writing, directories, the clock, for all the apps | |
| `fromgeom.lua` | a geom configuration as `.avl` text (geom/DESIGN.md §8 to §10), with each section's airfoils for the polars | |
| `cases.lua` | geom's run cases: the run case, the speed from the mass (iterated with the drag), Mach from the speed, sweeps, the points' records and the results files | |
| `polars.lua` | the √2 Reynolds-number grid, polar files and their checksums, each strip's polars and its drag (interpolated in log Re and Mach, blended, held past the ends), the job file | |

Arrays are by field (`g.vor.rcx[i]`, `g.strip.chord[j]`), one Lua array per Fortran array, so a
loop reads numbers, not tables. Derivatives with respect to the six freestream and rotation
components, the controls and the design variables are kept in one list per quantity, index q:
1 to 6, then 6 + control, then 6 + controls + design variable.

AVL's quirks are kept, since matching it is the test: SDUPL does not copy TANTE; the viscous
force is in CNC's derivatives but not in CNC; ENCALC's design derivative of ENV uses the normal
ENC; the Trefftz plane with both symmetry planes adds the doubly reflected image in the value
and subtracts it in the derivatives; the lift-axis derivatives SFFORC leaves uninitialized are
zero.

**Hinge moments** are AVL's: per control, the sum over every vortex the control turns of its force's
moment about the hinge line, times the control's gain there, over Sref Cref. Positive is along the
hinge vector. They take the panel's load as it is, with no hinge gap or balance, and include strips
of NOLOAD surfaces; with a Y symmetry plane they are the modelled half's alone. AVL also sums their
derivatives and prints them nowhere: left out.

**Bodies** (`body.lua`, loaded only for a file with a BODY) are AVL's lines of sources and doublets
along the axis of the shape in the BFIL file, their strengths set by the freestream and the rates
alone. They turn the flow at the surfaces' control points (added to the right-hand sides) and take
forces of their own (`fb`), which add to the totals and their derivatives. A body without a readable
BFIL is left out with a warning. AVL keeps the strengths it has when the reference point moves
between two solves in one session (a rate is then about the old point); vlm sets them anew, and gives
what a fresh AVL gives. Their velocities are computed at each solve and not kept.

**Eigenmodes** are AVL's: the rigid aircraft's 12 equations of motion linearized about the solved
run case, with the mass and inertia, the apparent masses of the strips, gravity and the stability
and control derivatives; the modes near zero (position and heading) are left out. As in AVL the
units must agree with each other: the mass file's `Lunit` scales the configuration's lengths, and
the apparent inertia is about the configuration's origin, not the CG. A blank line in a mass file
is a mass of zero, plus the adders. Where vlm differs from AVL on purpose:

- a parameter's name in a run case file is matched whole. AVL cuts it to 8 characters, and so
  reads `visc CL_u` as `visc CL_a` (and `CM_u` as `CM_a`), its own files' too;
- a run case that doesn't converge gets no eigenmodes; AVL goes on with what it has;
- a mass file without mass is an error; AVL divides by it.

With a geom case taken (`case <name>`), its speed, air, mass and gravity are in the parameters; the
inertias come from a mass file or `m`. A case with a mass and no speed gets the speed it is solved at.

## Rules for the board

foil's rules ([foil/DESIGN.md](../foil/DESIGN.md)) hold: no allocation in inner loops, powers
written out, at most 12 nested parser levels per file (checked with a Lua built with
`LUAI_MAXCCALLS=20`).

**On the board: sos.la, single precision.** Where the firmware's `sos.la` has `mv` (SOS with
sos.la.mv), `solve.lua` keeps the normalwash matrix and the three bound-vortex velocity matrices
(the velocities of each vortex at each bound vortex's midpoint, for the near-field forces) as
`sos.la.floats` rows, 4 bytes a number against a table's 9:

- each row is computed in one reused Lua table and copied into floats with `sos.la.comb`;
- the normalwash matrix is factored with `sos.la.lu` (Numerical Recipes' pivoting on scaled rows,
  not LAPACK's), and the unit solutions are solved with `sos.la.solve` once, about the origin;
- the factored matrix is then let go, before the velocity matrices are made: for a vortex that
  sees the freestream, rotation about a reference point X is rotation about the origin plus a
  uniform velocity, so `gucalc` moves the origin's solutions to any X with `sos.la.comb`;
- `velsum`'s products are `sos.la.mv`, up to 8 columns of circulations a call;
- the old results are released before each evaluation, so the collector can take them meanwhile.

So the matrices take 12 n² bytes after setup (16 n² during it), against 36 n² in doubles. On a
workstation, without `sos.la`, nothing changes: doubles, AVL's order, AVL's bits. The tests run the
board's path too, with a Lua stand-in for `sos.la` (`vlm/tests/fakela.lua`): in doubles it agrees with
AVL to 1e-10, in single precision to 1e-4 on the small cases; on the board the firmware's results
and the stand-in's agree to about 1e-12.

**Measured on a Pico Plus 2 W** (dev-3, SOS with sos.la.mv, release build, `-p -m 8M`). Every case
of `vlm/tests/avl/cases.txt` up to 660 vortices (20 of 23; `gap`, `d81` and `d81_trim`, over 1,000,
don't fit) agrees with AVL to 1e-4 relative, with a floor of 0.1% of the file's largest number,
except:

- quantities that are zero by symmetry (CLp, Clp ... in a symmetric case) come out about 1e-6
  instead of 1e-16: single precision's noise;
- `ow` and `ow_trim` (a business jet at Mach 0.89, 660 vortices) lose a few more digits: rate and
  sideslip derivatives (CDq, CLq, Clb) to 4e-4, one strip's centre of pressure to 6e-4;
- in `vanilla.fs` the fin's strips carry ~1e-17 of load in a symmetric case, and their C.P.x/c,
  cm over cl, is noise over noise in AVL's file and the board's.

So 1e-3 is the board's tolerance against AVL. In doubles (pure Lua, before sos.la.mv) the board
agreed to 2e-13, the rest of the digits differing because its libm rounds sin, cos, atan2 and sqrt
differently from glibc; it fitted only up to about 330 vortices.

| case | vortices | setup | exec | total | memory |
|---|---|---|---|---|---|
| `plane` (α) | 56 | 1.8 s | 2.8 s | 5 s | 0.4 MB |
| `plane_trim` (CL, Cm) | 56 | 2.0 s | 5.8 s | 9 s | 0.4 MB |
| `square` | 128 | 13 s | 0.7 s | 14 s | 0.5 MB |
| `sample` | 285 | 47 s | 3.3 s | 52 s | 1.4 MB |
| `vanilla` (trim) | 294 | 62 s | 12 s | 77 s | 2.1 MB |
| `fw_a4` (α) | 320 | 67 s | 4.2 s | 74 s | 1.8 MB |
| `fw_trim` (CL, Cm) | 320 | 55 s | 10 s | 68 s | 1.8 MB |
| `asondnaca` | 352 | 73 s | 5.2 s | 82 s | 2.1 MB |
| `supergee` (trim) | 632 | 263 s | 38 s | 309 s | 6.0 MB |
| `longwing` | 640 | 319 s | 14 s | 336 s | 5.8 MB |
| `ow_trim` (CL) | 660 | 324 s | 25 s | 377 s | 5.9 MB |

Memory is the script's after setup, as `collectgarbage("count")` gives it. The same `fw_trim` in
pure Lua and doubles on the same image: setup 113 s, exec 91 s, 207 s, 6.3 MB. What is left is
mostly setup's Biot-Savart loops (about 4 n² vortex-pair velocities, in Lua), and at 660 vortices
the pool's free room: the PSRAM pool holds about 7.7 MB for a script, and the peak at 640 was
7.3 MB, so about 700 vortices is the ceiling. The code itself takes about 220 KB once loaded, so
vlm needs a board with PSRAM: a plain Pico 2 W (dev-1, 388 KB of heap for everything) runs out of
memory loading the modules.

**Hinge moments, bodies and eigenmodes, measured** (dev-3, 2026-12-24, SOS 2780bdba, release build,
`-p -m 6M`). Forces, hinge moments, body forces and eigenvalues agree with AVL to 5e-5 or better
(numbers that are zero in AVL but for rounding: below 0.1% of the file's largest result):

| Model | Vortices | `x` | `n`, a run case | Peak |
|---|---|---|---|---|
| `plane` (trim) | 56 | 4.8 s | 4.0 s | 1.4 MB |
| `pods` (3 bodies) | 88 | 5.5 s | | 1.2 MB |
| geom's flying wing, speed from its mass | 70 | 3.9 s | 1.3 s | 1.4 MB |
| `bd` (a body, 7 run cases) | 484 | 117 s | 14 to 17 s | 5.7 MB |

`bd` comes close to the launcher's 6 MB. Its 7 run cases (`n 0`) took 104 s, and each left about
4 KB more in use.

**The launcher asks for 6 MB** (`vlm/bin/vlm`). SOS sets a script's whole `-m` aside when it starts (since
2026-12-23), in one piece, so 8 MB, the size above, can't be had any more: just after a boot the
largest piece is 7.7 MB. The largest models (`supergee`, `longwing`, `ow_trim`: 630 vortices and
up) need more than 6 MB. Run them by hand, with nothing else in PSRAM:

    lua -p -m 7M ~/bin/vlm <file>

On a Pico Plus 2 W (2026-12-24) `longwing`, 640 vortices, solves this way in about 3.5 minutes from
start to result, with the workstation's figures. From the launcher it ends with "not enough memory"
and this command as the hint. `supergee` and `ow_trim` haven't been tried on the board at 7 MB.

**Time on a workstation:** the LU is n³/3 multiply-adds; at 1,038 vortices (`d81`) it takes 7 s,
the influence matrices 2 s, a solve 0.6 s per Newton iteration (plain Lua 5.5, x86-64).

**Profile drag from polars** (geom/DESIGN.md §15) goes through `aero.lua`'s strip drag: a strip
with polars (`g.spolar[j]`, set by `polars.attach` for a flight condition) takes its cd and dcd/dcl
from them instead of from CDCL, so the stability derivatives include it, and how far its cl is past
a polar's end is kept (`g.stallby`). The lattice keeps, for each strip, its section and fraction
between sections (`isec`, `fsec`), which the polars' blend needs.

## Installing on a board

`./install.sh [<user>@]<host>` (README.md) puts vlm in the user's `~/apps/vlm` with the launcher
`vlm` in `~/bin`, and the geom, foil and airfoils modules it loads beside it in `~/apps`; the `.avl`
files and their airfoil files go anywhere in the home.
