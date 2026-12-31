# geom: parametric geometry (settled 2026-12-19)

How a configuration is described by surfaces, panels and stations. The description is the
aircraft's shape only, the same for every program that uses it: vlm (milestone 7 of
[vlm/DESIGN.md](../vlm/DESIGN.md)), other solvers, mesh generators. What one program needs beyond the shape,
such as vlm's vortex lattice, lives in that program's **scope** (Part B), never in the geometry.
It replaces the model of the old `geom` editor, which placed every section by its leading edge
(its code and notes are in git history, before 2026-12-19).

The code: `config.lua` (a configuration and every change to it), `shape.lua` (stations, checks,
figures, reference values, vlm's totals), `store.lua` (the file), `editor.lua` and `geom.lua`
(the editor, on `tui/`); `geom/tests/geom.lua` checks §11's examples, the operations and the editor.

Part A, the geometry, and Part B's rules and its vlm scope are settled (2026-12-19), except the
open items in §16; Part E (run cases, results, polars) settled the same day.

Axes and units: `x` back, `y` right, `z` up (AVL's); metres and degrees.

# Part A: the geometry

## 1. Terms

| Term | Meaning |
|---|---|
| **Surface** | One lifting surface (wing, winglet, fin, end plate). Placed by its reference point, made of one or more panels, optionally mirrored. |
| **Station** | A cross-section of the surface: a quarter-chord point, a chord, a twist, an airfoil. |
| **Panel** | The straight stretch between two consecutive stations. Carries sweep, dihedral and twist. |
| **Reference point** | The quarter-chord point of the surface's root station (station 0). |

A surface with n panels has n + 1 stations, so at least two.

## 2. Placing a surface

The reference point `P0` is given in one of two ways:

1. **Fixed:** `P0 = (x, y, z)`.
2. **Attached** to a station of another surface (the parent): winglets, end plates, fins, a
   T-tail's stabiliser. The child follows when the parent changes.

An attachment has three settings:

| Setting | Values | Default |
|---|---|---|
| station | an index of the parent's stations, 0 = root | the tip |
| align | `le`, `qc` or `te`: which point of the child's root chord goes on the same point of the parent's station | `qc` |
| offset | `(dx, dy, dz)`, in aircraft axes, not rotated with the panel | `(0, 0, 0)` |

With `A` the parent station's chosen point, `c_p` its chord, `c_0` the child's root chord:

```
A   = parent station's quarter-chord point + (f · c_p, 0, 0)
P0  = A − (f · c_0, 0, 0) + offset
f   = −1/4 for le,  0 for qc,  3/4 for te
```

Rules:

- The parent must be defined before the child, and attachments can't form a loop.
- **Deleting what a child is attached to is refused**, naming the child ("winglet is attached to
  station 2 of wing"): a surface with children, or a panel whose tip station holds one (settled
  2026-12-19). Inserting or removing a panel renumbers the attachments to the stations after it,
  so each child stays on the same station. A child attached to the tip (station not given)
  follows the tip: a panel added at the end or the last one removed moves it.
- Station indices count only the stations defined here. Stations a program adds for itself (vlm
  adds some at control ends, §10) don't count, so they never move an attached surface.
- **Root chord, root twist and root airfoil are inherited by default.** Until given, each is taken
  from the parent station the child is attached to, and follows every change to it. Each is
  overridden on its own: once given, it is the child's and parent changes no longer reach it;
  clearing it returns to inheriting. While the chord is inherited, `le`, `qc` and `te` alignment
  place the child the same.
- The inherited twist is the parent station's twist θ_k, the sum of the parent's root twist and
  its panels' increments up to that station, not the last panel's increment.
- On a near-vertical child (winglet, fin), twist is toe-in or toe-out, so an inherited wing-tip
  washout of −3° becomes 3° of toe on the winglet. Override it to 0 when that's not wanted.

## 3. From one station to the next

Each panel k (from station k-1 to station k) has:

| Parameter | Symbol | Meaning |
|---|---|---|
| span | `b` | length of the panel measured in its own plane, perpendicular to `x`; > 0 |
| sweep | `Λ` | angle of the quarter-chord line, measured in the panel's own plane, positive back |
| dihedral | `Γ` | angle of the panel's plane above the `x-y` plane, positive up; 90 is a fin pointing up |
| twist | `τ` | change of twist from station k-1 to station k, positive nose up |
| tip chord | `c_k` | chord of station k |
| tip airfoil | | station k's airfoil (§3a): a name in the airfoil database, the previous station's (default), or interpolated (a middle station only) |

The quarter-chord point, chord and twist of station k:

```
P_k = P_(k-1) + b · ( tan Λ,  cos Γ,  sin Γ )
c_k = given
θ_k = θ_(k-1) + τ
```

with `θ_0` = the root twist (the surface's incidence), `c_0` the root chord and the root airfoil
given (or inherited, §2).

- **Span is measured along the panel, not projected on `y`.** A panel with Γ = 2° and b = 0.25
  reaches y = 0.2498, not 0.25. A winglet's span is its height.
- **Sweep is measured in the panel's plane**, so for a fin (Γ = 90°) it is the sweep seen from the
  side. Seen from above, a panel with dihedral looks more swept: tan Λ_plan = tan Λ / cos Γ.
- **Sweep is of the quarter-chord line**, not of the leading edge. With taper the leading edge is
  swept more than Λ.
- **Twist is relative**: a panel's τ is the change from the previous station, so twist adds up
  along the surface.
- **Chord is in `x`** before twist, whatever the dihedral.
- **Twist turns the section about its quarter-chord point**, nose up positive, about the
  station's spanwise axis; at a panel break that axis, and the section's plane, bisect the two
  panels (§3a).
- **Airfoils** are names in the shared airfoil database ([airfoils/DESIGN.md](../airfoils/DESIGN.md)),
  placed and blended as §3a says.
- Angles of exactly ±90° (and 0°, 180°) use exact sines and cosines. Otherwise `cos 90°` gives
  6e-17 and a fin's tip sits 6e-17 off the centreline, which §4's check would refuse for a T-tail's
  stabiliser.

## 3a. Sections: planes, airfoils, and between stations

**The station's axes** (settled: bisecting, G1). Each panel has a spanwise direction
`e = (0, cos Γ, sin Γ)`. A station's spanwise axis `e_k` is its panel's at the root and the tip,
and at a break between panels the bisector of the two, `(e_left + e_right)` normalised. Its up
direction is `u_k = (0, −e_z, e_y)`: `+z` for a flat wing, `−y` (left) for a fin pointing up. The
section lies in the plane through `P_k` spanned by `x` and `u_k`.

**The airfoil, normalised** as XFOIL and AVL do: the leading edge is the point where the surface's
tangent is perpendicular to the line to the trailing edge (XFOIL's LEFIND), the trailing edge is
the midpoint of the first and last points; the airfoil is moved, turned and scaled so that the
leading edge is at (0, 0) and the trailing edge at (1, 0). A file drawn at an incidence or with a
chord other than 1 places the same.

**Placed** at station k: a normalised point (ξ, ζ) goes to

```
a  = (ξ − 1/4) · c_k              along the chord, from the quarter chord
h  = ζ · c_k                      across it
a' = a cos θ_k + h sin θ_k        twisted nose up about the quarter chord
h' = −a sin θ_k + h cos θ_k
Q  = P_k + a' · x̂ + m_k · h' · u_k
```

with `m_k = 1 / cos(δ/2)` at a break where the panels' dihedrals differ by δ, and 1 elsewhere: the
mitre stretch, so a cut square to either panel near the break shows the true airfoil. At 5° of
dihedral change it is 1.001; at 40°, 1.064.

**Which airfoil a station has** (settled 2026-12-19). Each station's airfoil is one of:

| Setting | The station's airfoil |
|---|---|
| a name | that airfoil from the database |
| `previous` (the default) | the airfoil of the nearest station before it that is not interpolated, and it follows that one's changes |
| `interpolated` (a middle station only) | the blend of the nearest stations before and after it that are not interpolated, at its fraction of the span between them |

- The root names its airfoil, or, when attached, inherits the parent station's until it names
  one (§2; settled 2026-12-19). The tip can't be interpolated, since it has no station after it.
- **A root with no airfoil** (only a surface placed at a fixed point can have one) is allowed while
  editing and shown as missing; a program refuses to use it, naming the surface ("wing: no airfoil
  at the root"). There is no silent default (settled 2026-12-19).
- **A name the database doesn't have** is accepted and kept, and the checks show it as a warning
  ("wing: e378 is not in the airfoil database"); a program that loads the airfoil refuses it then.
  So a configuration can be written before its airfoils are imported (settled 2026-12-19).
- **`flat`** is a built-in name, like the NACA ones: a flat plate, no camber and no thickness,
  generated and never stored. vlm takes it (AVL's section without an airfoil); a program that
  needs thickness, such as a mesh generator, refuses it.
- `previous` skips interpolated stations, so a station is never defined by one that depends on it.
- An interpolated station doesn't break the blend: with stations 0 (e387), 1 (interpolated) and
  2 (sd7037), the shape changes linearly from e387 to sd7037 along the whole span from 0 to 2,
  across the panel break at 1, where station 1 holds the blend at its fraction of that span.
  Without it, station 1 would take e387 (`previous`), and the change to sd7037 would happen on
  panel 2 alone.
- The blend is §3a's: upper with upper, lower with lower, linear at equal ξ. vlm treats it as it
  treats an inserted station's blend (airfoils/DESIGN.md §7).

**The upper side** faces `u_k`: up on a wing, left on a fin pointing up, and on a mirrored copy the
mirror image (right on the copy of a fin).

**Inverted** (a surface setting, off by default; settled 2026-12-19): every station of the surface
places its airfoil upside down, `ζ → −ζ` in §3a's placement, so the upper side faces `−u_k`: a
stabiliser with its camber down, a fin cambered to the right. It is placement, not a new shape:
the airfoil keeps its name, and its polars apply with CL and CM negated. vlm negates the camber.

**Between two stations the surface is ruled:** at a fraction t along the panel (by span), the
point at chord fraction ξ on the upper (lower) side is `(1 − t) · Q_(k−1)(ξ) + t · Q_k(ξ)`, the
two end sections' points at the same ξ on the same side, joined by a straight line. So:

- the quarter-chord line, the leading and trailing edges and the hinge lines are straight;
- chord changes linearly, and so do camber and thickness at each ξ: two airfoils blend linearly,
  upper surface with upper, lower with lower;
- with the same twist at both ends the sections between are flat airfoils; with different twists
  the section between turns almost linearly: its chord vector is the linear blend of the ends'
  chord vectors, so its twist is `atan2` of the blended `c sin θ` and `c cos θ`. That is exactly
  how AVL interpolates incidence between sections, so vlm's inserted stations (§9) lie on this
  surface.

For the points at equal ξ, each end's upper and lower surfaces are splined from the airfoil file
(split at the leading edge).

## 4. Symmetry

Each surface has its own mirror flag (default on). A mirrored surface has a copy with `y` negated;
a surface that is not mirrored is whole as given.

Mirroring and attachment are independent. A child's flag is its own, not copied from the parent:

| Configuration | Parent | Child | Child's root |
|---|---|---|---|
| winglet, end plate | wing, mirrored | mirrored | off the centreline; the copy lands on the copy of the wing tip |
| twin fins | wing, mirrored | mirrored | at a station off the centreline |
| centre fin | wing, mirrored | not mirrored | wing station 0, on the centreline |
| T-tail | fin, not mirrored | stabiliser, mirrored | fin tip, on the centreline |

Checks:

- A mirrored surface must have every station at `y ≥ 0` (error).
- A child that is not mirrored, attached off the centreline (`y > 0`) to a mirrored parent, puts a
  surface on one side only: a warning, not an error, in case it is meant.

The geometry is always whole: a solver may use the symmetry, but the shape does not assume
symmetric flight.

## 5. Control surfaces

A control surface on a surface is:

| Field | Meaning |
|---|---|
| name | `elevon`, `aileron`; the same name on several surfaces is one control |
| `η1`, `η2` | start and end as a fraction of the surface's span, 0 ≤ η1 < η2 ≤ 1 |
| `cf1`, `cf2` | control chord as a fraction of the local chord at η1 and at η2; the hinge is at x/c = 1 − cf. `cf2` defaults to `cf1` |
| gain | degrees of deflection per unit of the control variable, usually 1 |
| mirror sign | on the mirrored copy: +1 deflects as the mirror image (elevator, elevon pitch), −1 the opposite (aileron) |

- **Every span fraction is along the surface**: a fraction of the summed panel spans `Σ b`, the
  length measured as in §3, never of the span seen from above. So η works the same on a wing, a
  winglet or a fin.
- **Two chord fractions**, one at each end. At a station in between, cf is interpolated linearly
  in η, and the hinge line is straight between stations: a control within one panel has a
  straight hinge from (η1, cf1) to (η2, cf2), and one spanning a panel break has a hinge with a
  kink at the break, as the surface itself has.
- **The hinge axis** runs along the hinge line from root to tip. Positive deflection follows the
  right-hand rule about it: trailing edge down on a horizontal surface, trailing edge to the
  right (+y) on a fin whose span goes up.
- **The mirror sign only exists on a mirrored surface.** A control on a surface that is not
  mirrored, like a centre fin's rudder, is deflected as given, so it is asymmetric by nature.
- **Twin rudders need sign −1.** The mirror image of a deflection on a mirrored fin is a toe-out
  (both trailing edges outboard); −1 deflects both trailing edges the same way, which is what a
  rudder does.

## 5a. Reference values (settled 2026-12-19)

`Sref`, `Cref` and `Bref`, which forces and moments are divided by to make coefficients, belong to
the geometry, so every program's coefficients are comparable. Each is given, or computed from the
**main surface** (a setting of the configuration naming one surface; default the first mirrored
surface), its mirrored copy included, projected on the `x–y` plane:

| Value | Computed |
|---|---|
| `Sref` | the planform area seen from above |
| `Cref` | the mean aerodynamic chord, ∫c² dy / ∫c dy over that planform |
| `Bref` | the tip-to-tip span, on `y` |

A given value overrides the computed one and stays as given. Projected, so a winglet modelled as
its own surface does not add to the reference area.

**The moment reference point** defaults to the quarter chord of the main surface's mean
aerodynamic chord, moved to `y = 0` (settled 2026-12-19): over the same projected planform,

```
x = ∫ c · x_le dy / ∫ c dy  +  MAC / 4        the MAC's leading edge, plus a quarter MAC
y = 0
z = ∫ c · z dy / ∫ c dy                       the MAC's height
```

with the chord, leading edge and height linear along each panel. For §11's wing:
`0.172 0 0.009` (the 2° of dihedral raise the MAC 9 mm). Each of x, y, z given overrides its
computed value. Run cases move it (the CG for each case), without changing the geometry; mass properties, if
they come, belong with cases too.

# Part B: program scopes

## 6. Rules for scopes

- A scope holds one program's settings: `vlm` now, others when they come. It is named after the
  program and stored with the configuration, after the geometry.
- **The geometry is complete without any scope.** A program with no scope, or no setting for a
  surface or panel, uses its defaults. Removing a scope changes no shape.
- **A scope refers to the geometry by surface name and panel number**, and adds nothing to the
  shape: no stations, no surfaces. Stations a program needs for itself (vlm's at control ends)
  are made when it reads the geometry, never stored.
- **The editor keeps scopes in step:** inserting, removing or reordering a panel, or renaming a
  surface, moves or renames its settings in every scope. A setting naming a surface or panel that
  no longer exists is an error on loading, not ignored.
- A program reads only its own scope, and ignores the others.

# Part C: the vlm scope

vlm turns the geometry into AVL's input (`SURFACE`, `SECTION`, `CONTROL`), which it already
reads and solves, and which AVL 3.52 can run to check it.

## 7. Settings

| Setting | Where | Default (provisional) |
|---|---|---|
| `nc`: chordwise vortices | per surface | 8 |
| chordwise spacing | per surface | `cosine` |
| `ns`: spanwise vortices | per panel | 12 per metre of the panel's span, at least 1 |
| spanwise spacing | per panel | `cosine` |

Spacings are named: `uniform`, `cosine` (denser at both ends), `sine-root` (denser at the panel's
root end), `sine-tip` (denser at its tip end). They are AVL's spacing parameter 0, 1, 2 and −2.

**Profile drag** (settled 2026-12-19):

- **The airfoils are the source.** With foil's polars (milestone 6), each strip's CL–CD comes from
  its airfoil (or the blend of two) at the strip's Reynolds number for the run case's speed.
  Until then a configuration has no profile drag, and vlm says so rather than showing 0.
- **`CDCL` per surface, optional:** AVL's three-point CL–CD curve by hand, overriding the
  airfoils on that surface; written to the `.avl` as is.
- **`CDp`, one for the configuration**, default 0: drag no surface accounts for (fuselage, gear).

## 8. AVL sections

For each station:

```
Xle = P_x − c / 4      Yle = P_y      Zle = P_z      Chord = c      Ainc = θ
```

AVL does not rotate the geometry for `Ainc`: it tilts only the normals of a flat lattice, so the
twist's axis and the section planes of §3a change nothing in vlm.

A mirrored surface gets `YDUPLICATE 0.0`. `IYsym` stays 0: the lattice is always whole, so
asymmetric controls and sideslip work.

Each station's `SECTION` carries `Nspan Sspace` for the stretch to the next station (AVL's
per-section form), and the `SURFACE` line gives only `Nchord Cspace`. AVL's spanwise positions
are along the y–z trace, which is the span along the surface of §3, so η and the vortex spacing
use one measure.

Airfoils are written inline, as `AIRFOIL` and the database file's points (amended in
implementing, 2026-12-19, from `AFILE <path>`): AVL reads them the same way, the file then runs on
any machine (the board's `~/airfoils` isn't on the workstation), and AVL's READBL takes a UIUC
name line such as `E387`, letters and digits it can read as a number, for coordinates and then
uses no camber. A NACA 4-digit section is AVL's `NACA`, `flat` writes nothing, and a blend (an
interpolated or inserted station), an inverted surface or a NACA 5-digit section is written as the
blended camber line with the blended thickness about it (airfoils/DESIGN.md §7). The writer is
`vlm/fromgeom.lua`; `vlm/tests/fromgeom.lua` checks it against §11, and AVL 3.52 ran its files
(`vlm/tests/avl/geomfw1.avl`, `geomfw2.avl`).

## 9. Controls

AVL attaches a control to sections and deflects the strips between two consecutive sections that
both carry it. So:

1. If `η1` or `η2` falls between stations, vlm **inserts** a station there, interpolated along
   its panel. The position is exact (a panel is a straight line). The chord is linear. The twist
   is interpolated the way AVL interpolates it between sections (`atan2` of the linear `c sin θ`
   and `c cos θ`), so the inserted station changes nothing but where the strips are cut.
2. Every station from `η1` to `η2`, inclusive, gets the `CONTROL` line
   `name gain (1−cf) 0 0 0 sign`, with that station's cf (cf1 at η1, cf2 at η2, linear in η
   between). `0 0 0` is AVL's default hinge axis, along the hinge points.
3. AVL mirrors the hinge axis with the surface, so §5's mirror sign is AVL's `SgnDup` as is.

## 10. The lattice at inserted stations

An inserted station splits its panel's `ns` between the two pieces in proportion to their
length, rounded, at least 1 each; each piece gets the panel's spacing. With `cosine`, strips bunch
at the control's ends, where the load jumps when it deflects. A panel with an inserted station
therefore has `ns` strips (or 1 more, when a piece is rounded up to 1), not exactly the
distribution it would have without the control.

**Totals shown** with the configuration: vortices n = Σ nc · ns over surfaces and panels (twice for
mirrored surfaces), and the memory vlm needs for them, about 36 n² bytes (../vlm/DESIGN.md): 320
vortices need 3.7 MB.

## 11. Worked examples

A flying wing with a winglet, to check the formulas by hand. Stations from §3, AVL columns from §8.

**Wing**, fixed at `P0 = (0.075, 0, 0)`, mirrored, root chord 0.30, root twist 0.

| Panel | b | Λ | Γ | τ | tip chord |
|---|---|---|---|---|---|
| 1 | 0.25 | 20° | 2° | −1.25° | 0.24 |
| 2 | 0.35 | 20° | 2° | −1.75° | 0.15 |

Controls: `elevon` η 0.25 → 1.0, cf 0.25, sign +1; `aileron` the same, sign −1.

**Winglet**, attached to the wing's tip, mirrored, root chord and twist inherited (0.15, −3°).

| Panel | b | Λ | Γ | τ | tip chord |
|---|---|---|---|---|---|
| 1 | 0.10 | 30° | 80° | 0° | 0.08 |

Resulting stations (`s` = distance along the surface from the root):

| Surface | Station | s | P_x | P_y | P_z | Xle | Chord | Ainc | CONTROL |
|---|---|---|---|---|---|---|---|---|---|
| Wing | 0 | 0 | 0.0750 | 0 | 0 | 0 | 0.30 | 0 | |
| Wing | vlm's, η = 0.25 | 0.15 | 0.1296 | 0.1499 | 0.0052 | 0.0636 | 0.264 | −0.68 | elevon, aileron |
| Wing | 1 | 0.25 | 0.1660 | 0.2498 | 0.0087 | 0.1060 | 0.24 | −1.25 | elevon, aileron |
| Wing | 2 | 0.60 | 0.2934 | 0.5996 | 0.0209 | 0.2559 | 0.15 | −3.00 | elevon, aileron |
| Winglet | 0 | 0 | 0.2934 | 0.5996 | 0.0209 | 0.2559 | 0.15 | −3.00 | |
| Winglet | 1 | 0.10 | 0.3511 | 0.6170 | 0.1194 | 0.3311 | 0.08 | −3.00 | |

(The inserted station's Ainc is −0.682° by §9's `atan2` rule, which weights the ends by their
chords: `atan2(0.4 · 0.30 · sin 0 + 0.6 · 0.24 · sin(−1.25°), 0.4 · 0.30 · cos 0 + 0.6 · 0.24 · cos(−1.25°))`.
Linear in s it would be −0.75°.) Check, panel 1: `x = 0.075 + 0.25 · tan 20° = 0.1660`,
`y = 0.25 · cos 2° = 0.2498`, `z = 0.25 · sin 2° = 0.0087`, `Xle = 0.1660 − 0.24/4 = 0.1060`.

**T-tail.** A fin, fixed at `P0 = (0.9, 0, 0)`, not mirrored, root chord 0.20, one panel
b 0.20, Λ 30°, Γ 90°, τ 0, tip chord 0.12, with a `rudder` η 0 → 1, cf 0.30. A stabiliser
attached to the fin's tip, align `qc`, mirrored, root chord and twist inherited (0.12, 0°), one
panel b 0.25, Λ 5°, Γ 0°, τ 0, tip chord 0.08, with an `elevator` η 0 → 1, cf 0.30, sign +1.

| Surface | Station | P_x | P_y | P_z | Xle | Chord | CONTROL |
|---|---|---|---|---|---|---|---|
| Fin | 0 | 0.9000 | 0 | 0 | 0.8500 | 0.20 | rudder |
| Fin | 1 | 1.0155 | 0 | 0.20 | 0.9855 | 0.12 | rudder |
| Stabiliser | 0 | 1.0155 | 0 | 0.20 | 0.9855 | 0.12 | elevator |
| Stabiliser | 1 | 1.0373 | 0.25 | 0.20 | 1.0173 | 0.08 | elevator |

The fin is written without `YDUPLICATE` and its rudder line has no meaningful sign; the
stabiliser is written with `YDUPLICATE 0.0`, so its copy runs from the fin tip to y = −0.25 and
the elevator deflects both halves trailing edge down. A positive rudder moves the fin's trailing
edge to the right.

# Part D: the file

## 12. The configuration file (settled 2026-12-19)

One JSON file a configuration, read and written with `sos.json` on the board (so keys come back
sorted, and an empty list is written `{}`). It holds only what was entered: nothing derived, no
station positions. **A missing key is the default, or inherits**; a key present is an override.

```json
{"format": 2, "name": "fw1", "main": "wing",
 "surfaces": [
  {"name": "wing", "mirror": true,
   "at": {"x": 0.075, "y": 0, "z": 0},
   "root": {"chord": 0.30, "twist": 0, "airfoil": "e387"},
   "panels": [
     {"span": 0.25, "sweep": 20, "dihedral": 2, "twist": -1.25, "chord": 0.24},
     {"span": 0.35, "sweep": 20, "dihedral": 2, "twist": -1.75, "chord": 0.15, "airfoil": "sd7037"}],
   "controls": [
     {"name": "elevon",  "eta": [0.25, 1.0], "cf": [0.25, 0.25], "gain": 1, "sign": 1},
     {"name": "aileron", "eta": [0.25, 1.0], "cf": [0.25, 0.25], "gain": 1, "sign": -1}]},
  {"name": "winglet", "mirror": true,
   "attach": {"to": "wing", "station": 2, "align": "qc"},
   "panels": [{"span": 0.10, "sweep": 30, "dihedral": 80, "chord": 0.08}]}],
 "vlm": {"cdp": 0,
   "surfaces": {"wing": {"nc": 8, "panels": {"1": {"ns": 4}, "2": {"ns": 6, "spacing": "sine-tip"}}}}}}
```

| Key | Holds | Missing |
|---|---|---|
| `format` | 2 (the old editor's files are 1) | required |
| `name` | the configuration's name | required |
| `main` | the main surface's name (§5a) | the first mirrored surface |
| `ref` | any of `area`, `chord`, `span`, `x`, `y`, `z` given (§5a) | computed |
| `surfaces` | the surfaces, parents before children | required, at least one |
| surface `name` | unique in the configuration | required |
| surface `mirror`, `inverted` | §4, §3a | `true`, `false` |
| surface `at` / `attach` | exactly one: `{x, y, z}`, or `{to, station, align, offset}` (§2) | required; in `attach`, station = the tip, align `qc`, offset 0 |
| surface `root` | `chord`, `twist`, `airfoil` | each: inherited when attached; otherwise chord required, twist 0, airfoil missing (refused by programs, §3a) |
| `panels` | `span`, `chord` (the tip's), `sweep`, `dihedral`, `twist`, `airfoil` (§3) | span and chord required; angles 0; airfoil `previous` |
| panel `airfoil` | a name, or `"interpolated"` (not on the last panel) | `previous` |
| `controls` | `name`, `eta` [η1, η2], `cf` [cf1, cf2], `gain`, `sign` (§5) | `cf2` = `cf1`; gain 1; sign 1 |
| `cases` | the run cases (§13): `name`, `speed`, `mass`, `altitude`, `rho`, `nu`, `mach`, `cg` {x, y, z}, `set`, `sweep` | no cases |
| a program's name (`vlm`) | its scope (Part B): surfaces by name, panels by number as strings | the program's defaults |

The vlm scope: `cdp`, `ncrit` (default 9, §15); per surface `nc`, `cspacing`, `cdcl` (three
CL–CD pairs), and `panels`, each with `ns` and `spacing` (§7).

Loading rebuilds the configuration through the same functions the editing commands use, so a
file can't bring in what they refuse: an unknown surface in `attach` or a scope, a loop of
attachments, a panel number past the last, `"interpolated"` on the last panel.

## 12a. The editor (settled 2026-12-19: the layout is a starting point, adjusted in use)

**Full-screen and menu-driven, not commands:** the inputs in grids you move through with the
keys, and the derived figures beside them, recomputed as each value changes. As built (80×24,
§12's file; derived figures in cyan, inherited and default values dimmed):

```
 fw1.json  ── geom
 SURFACES │ place     stn align       x       y       z mirror inverted
 *wing    │ fixed                 0.075   0.000   0.000 yes    no
  winglet │        chord  twist airfoil
          │ root   0.300   0.00 e387
          │
          │  #   span sweep dihed  twist  chord airfoil    │   x      y      z
          │  1  0.250  20.0   2.0  -1.25  0.240 e387      │0.166  0.250  0.009
          │  2  0.350  20.0   2.0  -1.75  0.150 sd7037    │0.293  0.600  0.021
          │
          │ control     η1    η2   cf1   cf2  gain sign
          │ elevon    0.25  1.00  0.25  0.25  1.00   +1
          │ aileron   0.25  1.00  0.25  0.25  1.00   -1
──────────┴─────────────────────────────────────────────────────────────────────
 wing: span 1.200  area 0.271  AR 5.30  taper 0.50  MAC 0.235 at s 0.267
 ref from wing      S  0.271 c  0.235 b  1.199  moment pt  0.172  0.000  0.009
 vlm: 176 vortices, 1.1 MB    checks: ok
 Enter edit  a add d del  c check  v vlm  k cases  w web  u undo  s save  q quit
```

- **The grids**, top to bottom: the surface's placing and flags (an attached surface shows its
  parent, station, alignment and offset `dx dy dz`), its root, its panels with their stations,
  its controls, and the reference values. Up and Down move through a grid and on to the next;
  Tab goes round them and the surfaces' list. Enter or a digit edits a field; Enter on a field
  with a few values (mirror, align, sign, spacing) steps through them; Delete returns a field to
  inheriting or its default. On a wider terminal the stations also show Xle and s.
- **The keys:** `a` adds and `d` deletes the surface, panel or control under the cursor (a panel
  is added after the selected one, continuing it: same span, sweep, dihedral and chord); `r`
  renames the surface, or the configuration away from the list; `m` makes the surface the main
  one (§5a), again to return to the default; `c` lists the checks; `v` the vlm scope's screen
  (`nc`, chordwise spacing, `CDCL`, per panel `ns` and spacing with the strips they give, `CDp`);
  `k` the run cases' screen (§13: a list of cases; speed, mass, altitude, ρ, ν, Mach; the CG;
  each variable's value or constraint; a sweep; the speed and the main surface's Reynolds
  numbers derived below; `a`, `d`, `r` on the list);
  `w` writes the 3D page (§12b); `u` undoes (30 changes); `s` saves; `q` quits, asking first when there are unsaved changes.
  C-g cancels an edit or a question. Esc does too on a workstation, but on SOS a lone Esc
  swallows the key after it (SOS's `keys.h`), so nothing depends on it; `c` and `v` go back.
- **Placing:** typing a surface's name in `place` attaches to that surface's tip; typing `fixed`
  fixes the surface where it is, its inherited root chord, twist and airfoil written in as its
  own, so nothing moves.
- A file that doesn't exist is a new configuration: one surface, `wing`, to start from, written
  when saved. A format-1 file (the old editor's) is refused, not converted.
- What you type is in the left part of each row; what it gives is on the right and at the bottom,
  updated after each field: the stations (§3), the surface's span, area, aspect ratio, taper and
  MAC, the reference values (§5a), the vortex count and memory (§10), the checks.
- **The surface's figures are measured along the surface** (settled 2026-12-19), as η and the
  panel spans are: span Σ b, area Σ b (c_(k−1) + c_k)/2, both halves when mirrored, the MAC at
  its distance `s` from the root. So a winglet or a fin has real figures. The reference values
  below them stay projected (§5a), so for a wing with dihedral the two lines differ slightly.
- One screen per program scope (`v` for vlm's settings), so scope settings stay out of the
  geometry's screen, as Part B keeps them out of the geometry.
- Later, perhaps: a plan and front view drawn in characters.

**The gap in SOS, and the split** (settled 2026-12-19). SOS has the terminal side of a
full-screen program in C, shared by `edit`, `more` and `watch` (`src/edit/`): `screen.c` lays out
text (character widths, and controls, invalid UTF-8 and invisible characters shown as `?`, so text
from a file can't send the terminal a sequence) and drives frames, sending only the rows whose
hash changed, in pieces when the channel has less room than a row; `fsterm.c` takes the alternate
screen, asks the size and follows resizes over SSH, and paces output to the channel; `shell/keys.h`
decodes keys. A Lua script has only `sos.input`, a whole line at a time. So:

1. **In SOS, C: `sos.screen`**, that driver exposed to Lua **by rows, not bytes**: Lua says what
   each row shows, C decides what goes to the terminal and when. No raw escape sequences from
   Lua, so `screen.c`'s guarantees hold for whatever a script displays. In SOS's main from
   f7b10309 (#1439, 2026-12-19; SOS's docs/lua.md, "A full screen", has the details):

   | Call | Does |
   |---|---|
   | `s = sos.screen.open()`, `s:close()` | take the terminal (alternate screen), give it back; also at a `<close>` variable's end and the script's |
   | `s:size()` | rows, columns |
   | `s:key([seconds])` | flush, then one key by name: `"up"`, `"enter"`, `"tab"`, `"C-s"`, `"a"`, `"é"`, ..., `"resize"`; nil on timeout |
   | `s:row(r, spans)` | what row r shows: a string, or a list of strings and `{text, attributes}` (`bold`, `dim`, `underline`, `reverse`, a colour, `on_<colour>`) |
   | `s:cursor(r, c)`, `s:cursor()` | where the cursor is shown, or hidden |
   | `s:flush()` | send the rows set since the last flush; SOS sends the terminal only those that changed |

   Ctrl-C stops the script; what it prints while the screen is open is dropped; one screen at a
   time, and only for a script in a shell's foreground.
2. **In Lua: the widgets** (forms, lists, menus, a one-field line editor), where requirements
   change most and iteration is cheap. It starts in `apps/` (its own directory, `tui/`), and
   moves into SOS when an SOS tool needs it; until then it uses only `sos.screen` and plain Lua,
   nothing else from `apps/`, so the move is a copy (settled 2026-12-19). Written: a canvas, a
   line editor, a list, a grid of fields edited in place, and an app loop with panes, `ask` and
   `confirm` ([tui/README.md](../tui/README.md)).
3. **On a workstation**, the same calls written in Lua over ANSI sequences and a raw terminal, so
   geom runs on both, as foil and vlm do (`tui/tui_ansi.lua`).
4. **geom** on the widgets.

A Pico 2 W runs one Lua script at a time: while geom is open no other Lua script runs there (C tools such as
`edit` still do). A Pico Plus 2 W runs others beside it.

**Installing on a board:** `pkg install geom` (README.md) puts geom in the user's
`~/apps/geom`, tui and airfoils beside it, and the launcher `geom` in `~/bin`. The
board's image must have `sos.screen` (SOS f7b10309 or later).

**A board with PSRAM** (settled 2026-12-19), as foil and vlm need: loaded on dev-1 (SOS
f7b10309), tui takes 32 KB, config 36 KB, shape 19 KB and the editor about 50 KB more, some
160 KB resident, while a script on a Pico 2 W without PSRAM gets about 180 KB (253 KB free, less
SOS's 64 KB reserve), and compiling `editor.lua` there runs out. SOS loads Lua source only, so
debug information can't be stripped. Fitting a plain Pico 2 W would mean loading the screens on
demand and trimming; not planned.

## 12b. The 3D page

`w` in the editor (2026-12-22) writes the configuration as it is on the screen, saved or not, as one
HTML file with its own WebGL viewer and nothing fetched from elsewhere: on the board
`~/public_html/<configuration>.html`, for SOS's `httpd`; on a workstation beside the configuration's
file.

- **The shape is §3a's:** `view.lua` normalises and splines each airfoil, blends, places each
  station's section (24 cosine-spaced steps a side), and the page joins the stations with straight
  lines, which is what "ruled" means. Mirrored copies, controls (undeflected) and figures are shown.
- **What can't be drawn is said on the page:** an airfoil the database lacks, or a root without
  one, is drawn flat; a surface that can't be placed is left out.
- **Files:** the page is written beside the old one and renamed over it. A page of that name that
  geom didn't write is left alone, and the editor says so.
- **The code loads when `w` is pressed**, with foil's splines and NACA sections (`../foil`).
- **Tried on dev-3** (Pico Plus 2 W, 2026-12-22): `w` on `geom/examples/fw1.json` takes 1.3 s; the page,
  19.6 KB, comes over HTTP in 0.2 s, byte for byte what a workstation writes. Its script was run under
  Node with a stand-in for WebGL and its shaders compiled; not yet looked at in a real browser.

# Part E: run cases, results and polars

Settled with the user 2026-12-19, one question at a time. Items marked *(chosen in
implementing)* are mine, adjustable.

Implemented 2026-12-19: the cases in `config.lua` (`case_add`, `case_set`, `case_cg`,
`case_hold`, `case_sweep`, read and checked on loading) and their screen in the editor (`k`); the
air and the speed in `shape.lua`; the solving, the results and the polars in vlm
(`vlm/cases.lua`, `vlm/polars.lua`, the commands `cases`, `case <name>`, `run`, `polars`,
vlm/DESIGN.md); the job runner in foil (`foil/polars.lua`). `vlm/tests/cases.lua` checks them with
made-up polars of known numbers, and one short real polar.

## 13. Run cases

A strip's Reynolds number needs a flight speed, which AVL's OPER doesn't have, so the
configuration carries its run cases.

- **Where:** a top-level `cases` list in the configuration file, beside `ref`, shared by every
  program, not in a scope. Each case is named (unique, as surfaces are).
- **Speed:** `speed` (m/s), or `mass` (kg), the speed then the one that flies the point's CL,
  W = ½ ρ V² Sref CL, with g = 9.80665. A given speed wins when both are set. With a mass and
  polars, the strips' Reynolds numbers depend on CL, so vlm iterates: solve, speed from CL, Re,
  again, until the speed moves less than 0.1% *(chosen in implementing: at most 8 passes)*. A
  point with CL ≤ 0 and only a mass has no speed: it is solved without profile drag and says so.
- **Air:** `altitude` (m, default 0) gives the ISA density and viscosity (troposphere, Sutherland's
  law); `rho` (kg/m³) and `nu` (m²/s), if given, override either.
- **Mach:** `mach` if given, else V/a from the speed and the air (0 when there is no speed); the
  lattice uses it (AVL's Prandtl–Glauert). Rebuilding the lattice's matrices is most of a solve's
  time on the board, so with the speed from a mass the lattice's Mach changes only when the
  point's moves more than 0.01 from it *(chosen in implementing)*.
- **CG:** `cg` {x, y, z}, the moment point; each coordinate not given is §5a's. The mass is only
  for the speed: no inertias until dynamics come.
- **What is held: AVL's full set, by name,** in `set`: each variable, `alpha`, `beta`, the rates
  `p`, `q`, `r` (roll, pitch, yaw, as AVL's pb/2V, qc/2V, rb/2V) and each control by its name, is
  held at a value (a number) or set by a constraint (`{"cl": 0.4}`): `cl`, `cy`, the moments
  `rm`, `pm`, `ym` (AVL's stability axes), or a control's name for its deflection. A variable not
  given is 0. Angles and deflections in degrees.
- **Sweeps:** a case may sweep one value, `"sweep": {"alpha": [-2, 10, 1]}`: the value a
  variable is held at, or its constraint's value; a constraint's name (`{"cl": [0.1, 0.8, 0.1]}`)
  sweeps the value of whichever variable it sets. Everything else is held as the case says, trims
  solved again at each point. Start, end, step; the end included when the steps reach it.

```json
"cases": [
  {"name": "cruise", "mass": 1.2, "altitude": 300, "cg": {"x": 0.165},
   "set": {"alpha": {"cl": 0.35}, "elevon": {"pm": 0}}},
  {"name": "polar", "speed": 12, "set": {"elevon": {"pm": 0}}, "sweep": {"alpha": [-2, 10, 1]}}]
```

## 14. Results

- **One file per case**, beside the configuration: `fw1.json` → `fw1.results/<case>.json`. Each
  point is appended as soon as it is solved, so a run stopped by Ctrl-C or a reboot resumes after
  its last point. *(Chosen in implementing:* JSON Lines, a header line, then one line a point.)
- **Stale:** the header holds a checksum of what the results depend on: the geometry, the vlm
  scope and the case *(chosen: FNV-1a over their JSON)*. When it differs the results are shown
  stale, and the next run starts the file afresh.
- **A point's record:** the inputs as solved (alpha, beta, rates, deflections, speed, Mach, the
  Re range), the totals (CL; CD, its induced and profile parts; CY; the moments; span
  efficiency), the stability and control derivatives with the neutral point and static margin,
  the span loading per strip (y, z, chord, cl, c·cl/Cref, Re, profile cd), and whether it
  stalled (§15).

## 15. Airfoil polars and profile drag

- **The full polar per strip** (as XFLR5): each strip looks up its airfoil's whole CL–CD polar at
  the strip's own Reynolds number, V c / ν with its chord and the freestream speed; not a CDCL
  fitted per section, so it can't be checked against AVL (a `CDCL` given by hand still can, and
  overrides the airfoils on its surface, §7). A strip between two airfoils takes the blend of
  their polars at the same cl, weighted as the stations' airfoils blend *(chosen in
  implementing)*; on an inverted surface, the polar at −cl.
- **Reynolds numbers: a fixed grid shared by every configuration,** steps of √2: 10⁵ · 2^(k/2)
  rounded to two significant figures (… 35k, 50k, 71k, 100k, 140k, 200k, 280k, 400k, 570k, 800k,
  1.1M …), from 10k to 10M. A strip's polar is interpolated in log Re between the two around its
  Re.
- **Transition:** `ncrit` per configuration in the vlm scope, default 9; free transition.
- **Mach:** polars at Mach 0 while the case is under M 0.3; above, on a grid of 0.05 in Mach, a
  strip interpolating linearly in Mach too.
- **Who computes them:** vlm's `polars` lists what the cases need (airfoil, Re, Ncrit, Mach),
  marks what the database lacks, and writes the missing ones as a job file; foil runs it
  (`foil-polars <job>`), storing each polar as it finishes and going on
  after Ctrl-C or a reboot with the polars not yet done. Until then vlm solves without profile
  drag on the strips that lack a polar, and says which.
- **A polar** *(chosen in implementing)*: foil's viscous solution from 0° up in steps of 0.5°
  until 4 points in a row fail to converge (XFOIL's rule) or 20°, then from 0° down likewise to
  −12°, the boundary layers started afresh for each direction; stored in XFOIL's polar layout,
  `~/airfoils/polars/<name>/re<Re>_n<Ncrit>_m<Mach>.pol` (airfoils/DESIGN.md §6). Its CL
  range is from the lowest CL to the highest, the points between in order of alpha.
- **Off the polar:** a strip whose cl is past either end of its polar takes cd at that end, held,
  not extrapolated; the point is recorded as stalled, with the strips that left the polar and by
  how much. A sweep goes on past it; a trim reports it.
- **Seen in use (2026-12-20):** foil, like XFOIL, often stops converging a few degrees below 0° at
  these Reynolds numbers, and where varies from one Re to the next: of ten E387 and SD7037 polars
  from 71k to 400k, five reach −12°, the others stop between −6.5° and −2.5° (lowest CL −0.03 to
  −0.27). Restarting the boundary layers after each failed point didn't help. So a point whose
  trim puts strips at small negative cl (a flying wing at low alpha, elevons up) finds them off
  their polars' lower end, its drag held there: vlm says "OFF POLAR", apart from "STALLED" past
  the upper end. Open: smaller steps, or a model below the polar's lowest CL.
- **Copied polars:** the two airfoil databases stay distinct (airfoils/DESIGN.md A2), but a polar
  made on one machine may be copied into the other's `polars/<name>/` and is used as is, when the
  airfoil there is the same: each polar records a checksum of its airfoil's file, and a polar
  whose checksum differs from the local airfoil's is ignored, and reported.

## 16. Still open

- The editor (§12a) was checked on dev-3 (a Pico Plus 2 W, `lua -p`, 2026-12-19): every screen,
  edits with the figures following, attach and fix, vlm's `ns`, the checks with an airfoil the
  database lacks, save. It needs SOS with the fix for `sos.screen`'s keys (SOS #1443, in main from
  52481a9a, 2026-12-20): before it, a new screen's key count started as whatever the memory held,
  and geom reset the board with a hard fault in `s:key()`.

Settled 2026-12-19, for the record: a panel is the stretch between two stations (Q1); twist is
relative (Q2); attachment to any station, `le`/`qc`/`te`, offset (Q3); root chord, twist and
airfoil inherited until overridden (Q4); two chord fractions, span fractions along the surface
(Q5); mirroring per surface (Q6); spanwise vortices per panel, and solver settings in scopes;
section planes bisect panel breaks (G1); airfoils named, `previous` or `interpolated`, an
attached root inheriting, no silent default (`flat` built in), `inverted` per surface (G3);
profile drag from the airfoils, a per-surface `CDCL`, one `CDp`, in the vlm scope (G2);
`Sref`, `Cref`, `Bref` in the geometry, given or projected from the main surface; the moment
point the main surface's MAC quarter chord unless given, moved by cases (§5a); one JSON file,
format 2 (§12).
