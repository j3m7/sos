# AVL reference results

What AVL 3.52 (the 2025-09-03 release, built in double precision: `make gfortranDP` for plotlib,
`Makefile.gfortranDP` for the program, gfortran on x86-64) gives for the cases `vlm/tests/vlm.lua`
compares against.

`cases.txt` lists the cases: a name, the configuration file, which files are kept beside the forces
and derivatives (`fs` strip forces, `hm` hinge moments, `fb` body forces), and the run case's settings in AVL's OPER terms (`a:c=0.6` is AVL's `a c 0.6`: alpha set for CL 0.6;
`d1:pm=0`, control 1 set for zero pitch moment). `make.sh` runs each case through AVL:

```
load <input>.avl
oper
mrf                 machine-readable output, all digits
<the settings>
x
ft <name>.ft        total forces
st <name>.st        stability derivatives
fs <name>.fs        strip forces (where cases.txt says fs)
hm <name>.hm        hinge moments (where cases.txt says hm)
fb <name>.fb        body forces (where cases.txt says fb)
```

`sh vlm/tests/avl/make.sh ~/.local/bin/avl352` remakes them all. AVL's body forces have no titles (it
prints a wrong element, NUL characters): `make.sh` takes the NULs out.

## Eigenmodes

`modes.txt` lists the cases of `vlm/tests/modes.lua`: a name, the configuration, its mass file and run
case file, and settings (as above, or `m:v=40` for the parameter menu, `c1:b=20` for a trim setup).
AVL prints 8 digits of the eigenvalues at most, so `<name>.eg` comes from an AVL built with
`modes.patch`, which only adds output (each run case's 30 parameters, its system matrix with the
controls' columns, its eigenvalues and eigenvectors, at 17 digits) and takes out the root plot,
which needs an X display. In AVL's source directory `patch -p0 < modes.patch`, build as above, and
`sh make.sh <avl> <patched avl>`.

`plane`, `bd` (`.mass`, `.run`) are AVL's; `flywing.mass` (multipliers, adders, products of
inertia, a bad line) and `pods.mass` (another unit system) are made for these tests.

## The files

| Files | From |
|---|---|
| `plane`, `sample`, `vanilla`, `hershey`, `hers-zsym05`, `square`, `gap`, `longwing`, `asondnaca`, `supergee`, `ow`, `d81`, `testcdcl-section`, `testcdcl_surface`, `sub`, `bd` (`.avl`) and their airfoils and bodies (`.dat`) | AVL 3.52's `runs/` directory, unchanged (GPL-2.0-or-later, Mark Drela and Harold Youngren) |
| `flywing.avl` | made for these tests: a flying wing of 1.2 span, 25 degrees of sweep, 2 of dihedral, 3 of washout, a reflexed 9% section (its coordinates in the file), elevons with elevator and aileron mixing, a CL-CD polar for profile drag; about 7% static margin |
| `pods.avl`, `podsym.avl` | made for these tests, for the bodies: a wing and tail with a fuselage and two pods, one YDUPLICATEd, bodies between and after the surfaces, SCALE and TRANSLATE, at Mach 0.4; and half of it on a Y symmetry plane over a Z one, with a negative source core and a NOALBE tail |

Together they cover: Y and Z symmetry planes and images, YDUPLICATE, NACA, AIRFOIL and AFIL
sections, CLAF, ANGLE and AINC, chordwise and spanwise spacing with section fudging, controls
with gains and hinge axes, design variables, COMPONENT, NOWAKE, CDCL polars on sections and
surfaces, Mach number, and trim of alpha, beta and the rates by forces, moments and controls.

The port gives every number in these files to the last bit on a workstation, but some of `bd` and
of the `geomfw` ones (below), whose last bit or two differ (vlm/DESIGN.md says why); the tests allow
1e-10, for other math libraries.

`geomfw1` and `geomfw2` are written by vlm from geom configurations (`lua vlm/tests/fromgeom.lua
write`): §11's flying wing with its winglet, and a variant with an interpolated airfoil, an
inverted winglet with a NACA 5-digit tip, nc 6, sine spacing, a CDCL and CDp. AVL 3.52 ran them as
the other cases (`geomfw1`, `geomfw1_tr`, `geomfw2` in cases.txt).
