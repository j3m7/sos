# XFOIL reference results

What XFOIL 6.99 (double precision, Arch Linux `xfoil` 6.99-3) gives for the cases `foil/tests/foil.lua`
compares against. `e387.dat` is from XFOIL's `runs/` directory.

Made with input like this, with graphics off (`plop`, `g`):

```
naca 4412                  (or: load e387.dat, then pane for the *_pp / *_p* files)
psav n4412_pane.dat        the panel nodes
oper
pacc
n4412_inv.pol              the polar: aseq -4 10 2
aseq -4 10 2
alfa 4
cpwr n4412_a4.cp           Cp at the nodes
```

| Files | Airfoil | What |
|---|---|---|
| `n0012_*`, `n4412_*`, `n23012_*` | NACA sections, paneled (160 nodes) | nodes, polar from -4 to 10 degrees, Cp at 4 and 10 |
| `n4412_m05*` | NACA 4412 at Mach 0.5 | polar point and Cp at 2 degrees |
| `e387_pane.dat`, `e387_inv.pol`, `e387_a5.cp`, `e387_cl08.cp` | E387 as loaded (61 points, not repaneled) | polar from -2 to 8, Cp at 5 degrees and at CL = 0.8 |
| `e387_pp.dat`, `e387_pinv.pol`, `e387_pa5.cp` | E387 after `pane` | the same, repaneled |
| `e387_cadd20.dat` | E387 after `gdes`, `cadd 20 1 -0.1 1.1`, `exec` (65 points) | the coordinates, `save` |
| `n4412_vxtr*` | NACA 4412, Re 1e6, transition forced at 5% (`vpar`, `xtr 0.05 0.05`) | polar `alfa 0`, `alfa 4`, `aseq 6 10 2`; `dump` at 0 and 4 |
| `n4412_v.pol` | NACA 4412, Re 1e6, free transition | `aseq 0 12 2` (2 degrees does not converge) |
| `n4412_vcl.pol` | the same | `cseq 0.3 1.2 0.3` |
| `n0012_v3e6.pol` | NACA 0012, Re 3e6 | `aseq -2 14 2` |
| `e387_pv2e5.pol` | E387 after `pane`, Re 2e5 (laminar separation bubbles) | `aseq -2 10 1` (-1 and 10 do not converge) |

A viscous polar is made in one XFOIL session per file, after `visc <Re>` in OPER, since every point
starts from the last one's boundary layers: the tests run the same sequence. XFOIL leaves points
that do not converge out of the polar; the tests check that foil leaves out the same ones.

The polars give CL and CM to 4 decimals, CD and CDp to 5, transition x/c and index to 4;
the boundary layer dumps 5 or 6 decimals; the Cp files 5 decimals; the node files 7
significant digits. The tests allow half a unit in the last place.
