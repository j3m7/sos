-- The 3D view's page (geom/DESIGN.md §12b): HTML with a small WebGL viewer. view.lua puts the
-- configuration's name in place of @NAME@ and its model in place of @MODEL@.
return [==[
<!DOCTYPE html>
<!-- geom 3D view -->
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>@NAME@</title>
<style>
:root { --bg: #eef1f4; --ink: #1d2733; --dim: #5d6b7a; --box: #ffffffd9; --line: #c9d1d9; --ctl: #c65f12; }
@media (prefers-color-scheme: dark) {
  :root { --bg: #14191f; --ink: #e3e8ee; --dim: #93a1b0; --box: #1d242ddd; --line: #38434f; --ctl: #f0944a; }
}
* { box-sizing: border-box; }
html, body { height: 100%; margin: 0; }
body { font: 14px/1.45 system-ui, sans-serif; background: var(--bg); color: var(--ink); overflow: hidden; }
canvas { position: fixed; inset: 0; width: 100%; height: 100%; touch-action: none; cursor: grab; }
canvas:active { cursor: grabbing; }
#info, #views { position: fixed; left: 12px; background: var(--box); border: 1px solid var(--line); border-radius: 6px; }
#info { top: 12px; padding: 10px 14px; max-width: min(340px, calc(100% - 24px)); max-height: 45%; overflow: auto; }
#views { bottom: 12px; padding: 6px; display: flex; flex-wrap: wrap; gap: 4px; max-width: calc(100% - 24px); }
h1 { font-size: 16px; margin: 0 0 6px; }
table { border-collapse: collapse; font-variant-numeric: tabular-nums; }
th { font-weight: 400; color: var(--dim); }
th, td { text-align: right; padding: 1px 0 1px 14px; }
th:first-child, td:first-child { text-align: left; padding-left: 0; }
p { margin: 6px 0 0; }
.ctl { color: var(--ctl); }
.dim { color: var(--dim); }
button { font: inherit; color: inherit; background: none; border: 1px solid transparent; border-radius: 4px; padding: 4px 10px; cursor: pointer; }
button:hover, button:focus-visible { border-color: var(--dim); }
button[aria-pressed=true] { background: var(--line); }
</style>
</head>
<body>
<canvas id="gl" aria-label="3D view"></canvas>
<div id="info"><h1></h1><table></table></div>
<div id="views">
<button data-view="3d">3D</button><button data-view="top">Top</button><button data-view="front">Front</button><button data-view="side">Side</button>
<button id="lines" aria-pressed="true">Lines</button>
</div>
<script id="model" type="application/json">@MODEL@</script>
<script>
"use strict";
const model = JSON.parse(document.getElementById("model").textContent);
const NX = model.nx, NP = 2 * NX + 1;
const mix = (a, b, t) => a.map((v, i) => v + t * (b[i] - v));
const sub = (a, b) => a.map((v, i) => v - b[i]);
const cross = (a, b) => [a[1]*b[2] - a[2]*b[1], a[2]*b[0] - a[0]*b[2], a[0]*b[1] - a[1]*b[0]];
function unit(v) { const l = Math.hypot(...v); return l > 1e-12 ? v.map(x => x / l) : [0, 0, 1]; }

// Triangles are x y z nx ny nz; lines x y z. Faces are lit from both sides, so a normal's sign
// doesn't matter. x is aft, y to the right, z up.
const skin = [], flaps = [], lines = [];
const lo = [1e9, 1e9, 1e9], hi = [-1e9, -1e9, -1e9];

function build(s, sign) {
  const ribs = s.ribs.map(r => Array.from({ length: NP }, (_, i) => [r[3*i], sign * r[3*i + 1], r[3*i + 2]]));
  for (const p of ribs.flat()) for (let i = 0; i < 3; i++) { lo[i] = Math.min(lo[i], p[i]); hi[i] = Math.max(hi[i], p[i]); }
  const vertex = (out, p, n) => out.push(...p, ...n);
  const quad = (out, p, n) => { for (const i of [0, 1, 2, 0, 2, 3]) vertex(out, p[i], n[i]); };
  const flat = (out, a, b, c, d) => { const n = unit(cross(sub(c, a), sub(d, b))); quad(out, [a, b, c, d], [n, n, n, n]); };
  const segment = (a, b) => lines.push(...a, ...b);

  for (let k = 0; k + 1 < ribs.length; k++) {
    const A = ribs[k], B = ribs[k + 1];
    const normals = R => R.map((p, i) => unit(cross(sub(R[Math.min(i + 1, NP - 1)], R[Math.max(i - 1, 0)]), sub(B[i], A[i]))));
    const na = normals(A), nb = normals(B);
    for (let i = 0; i + 1 < NP; i++) quad(skin, [A[i], B[i], B[i+1], A[i+1]], [na[i], nb[i], nb[i+1], na[i+1]]);
    flat(skin, A[0], B[0], B[NP-1], A[NP-1]);                 // a blunt trailing edge
    segment(A[NX], B[NX]); segment(A[0], B[0]); segment(A[NP-1], B[NP-1]);
  }
  for (const R of [ribs[0], ribs[ribs.length - 1]])           // the ends, closed
    for (let i = 0; i < NX; i++) flat(skin, R[i], R[i+1], R[NP-2-i], R[NP-1-i]);
  for (const R of ribs) for (let i = 0; i + 1 < NP; i++) segment(R[i], R[i+1]);

  // The point at distance d along the surface and chord fraction xi of the upper or lower side.
  const at = (d, xi, lower) => {
    let k = 0;
    while (k + 2 < s.s.length && d > s.s[k + 1]) k++;
    const t = (d - s.s[k]) / (s.s[k + 1] - s.s[k]);
    const u = Math.acos(1 - 2 * Math.min(1, Math.max(0, xi))) / Math.PI * NX, j = Math.min(NX - 1, Math.floor(u));
    const x0 = (1 - Math.cos(Math.PI * j / NX)) / 2, x1 = (1 - Math.cos(Math.PI * (j + 1) / NX)) / 2;
    const f = (xi - x0) / (x1 - x0), i = lower ? NX + j : NX - j, i1 = lower ? i + 1 : i - 1;
    return mix(mix(ribs[k][i], ribs[k][i1], f), mix(ribs[k+1][i], ribs[k+1][i1], f), t);
  };
  const total = s.s[s.s.length - 1];
  for (const c of s.controls) {
    const [e1, e2] = c.eta.map(e => e * total), cuts = [e1, ...s.s.filter(d => d > e1 && d < e2), e2];
    const hinge = d => 1 - (c.cf[0] + (c.cf[1] - c.cf[0]) * (d - e1) / (e2 - e1 || 1));
    for (const lower of [false, true]) {
      for (let q = 0; q + 1 < cuts.length; q++)
        for (let m = 0; m < 4; m++) {
          const d1 = cuts[q] + (cuts[q+1] - cuts[q]) * m / 4, d2 = cuts[q] + (cuts[q+1] - cuts[q]) * (m + 1) / 4;
          const h1 = hinge(d1), h2 = hinge(d2);
          segment(at(d1, h1, lower), at(d2, h2, lower));
          for (let j = 0; j < 8; j++) {
            const x = (h, i) => h + (1 - h) * i / 8;
            flat(flaps, at(d1, x(h1, j), lower), at(d2, x(h2, j), lower), at(d2, x(h2, j + 1), lower), at(d1, x(h1, j + 1), lower));
          }
        }
      for (const d of [e1, e2])
        for (let j = 0; j < 8; j++) segment(at(d, hinge(d) + (1 - hinge(d)) * j / 8, lower), at(d, hinge(d) + (1 - hinge(d)) * (j + 1) / 8, lower));
    }
  }
}
for (const s of model.surfaces) { build(s, 1); if (s.mirror) build(s, -1); }

// The panel of figures.
const info = document.getElementById("info"), table = info.querySelector("table");
info.querySelector("h1").textContent = model.name;
function row(tag, cells) {
  const tr = table.insertRow();
  for (const c of cells) { const e = document.createElement(tag); e.textContent = c; tr.append(e); }
}
row("th", ["surface", "span", "area", "AR"]);
for (const s of model.surfaces) row("td", [s.name, s.span.toFixed(3), s.area.toFixed(3), s.ar.toFixed(2)]);
function para(text, cls) { const p = document.createElement("p"); p.textContent = text; p.className = cls; info.append(p); }
for (const s of model.surfaces) para(s.name + ": " + s.foils.filter((f, i) => f !== s.foils[i - 1]).join(" → "), "dim");
const controls = [...new Set(model.surfaces.flatMap(s => s.controls.map(c => c.name)))];
if (controls.length) para("controls: " + controls.join(", "), "ctl");
for (const n of model.notes) para(n, "");

// The view: orthographic, turned about the model's middle.
const VIEWS = { "3d": [215, 28], top: [0, 90], front: [180, 0], side: [-90, 0] };
const middle = lo.map((v, i) => (v + hi[i]) / 2), radius = Math.hypot(...sub(hi, lo)) / 2 || 1;
let az = 215, el = 28, zoom = 1, pan = [0, 0], showLines = true;
const key = "geom:" + location.pathname;
try { const v = JSON.parse(sessionStorage.getItem(key)); if (v) ({ az, el, zoom, pan } = v); } catch (e) { /* the first look */ }

const canvas = document.getElementById("gl"), gl = canvas.getContext("webgl", { antialias: true });
if (!gl) para("This browser has no WebGL, which the view needs.", "");
else {
  const compile = (type, text) => { const s = gl.createShader(type); gl.shaderSource(s, text); gl.compileShader(s); return s; };
  const prog = gl.createProgram();
  gl.attachShader(prog, compile(gl.VERTEX_SHADER, `
    attribute vec3 p; attribute vec3 n; uniform mat4 m; uniform mat3 r; uniform float bias; varying vec3 v;
    void main() { gl_Position = m * vec4(p, 1.0); gl_Position.z -= bias; v = r * n; }`));
  gl.attachShader(prog, compile(gl.FRAGMENT_SHADER, `
    precision mediump float; uniform vec3 color; uniform float lit; varying vec3 v;
    void main() {
      vec3 n = normalize(v); if (n.z < 0.0) n = -n;
      float d = max(dot(n, normalize(vec3(-0.4, 0.6, 0.7))), 0.0);
      float fill = max(dot(n, normalize(vec3(0.6, -0.7, 0.4))), 0.0);
      gl_FragColor = vec4(color * mix(1.0, 0.42 + 0.6 * d + 0.3 * fill, lit), 1.0);
    }`));
  gl.linkProgram(prog);
  gl.useProgram(prog);
  const U = name => gl.getUniformLocation(prog, name);
  const um = U("m"), ur = U("r"), ubias = U("bias"), ucolor = U("color"), ulit = U("lit");
  const ap = gl.getAttribLocation(prog, "p"), an = gl.getAttribLocation(prog, "n");
  const buffer = data => { const b = gl.createBuffer(); gl.bindBuffer(gl.ARRAY_BUFFER, b); gl.bufferData(gl.ARRAY_BUFFER, new Float32Array(data), gl.STATIC_DRAW); return b; };
  const bskin = buffer(skin), bflaps = buffer(flaps), blines = buffer(lines);
  gl.enable(gl.DEPTH_TEST);
  gl.enableVertexAttribArray(ap);
  const dark = matchMedia("(prefers-color-scheme: dark)");
  let queued = false;

  function scale() { return 0.85 * Math.min(canvas.clientWidth, canvas.clientHeight * 1.25) / 2 / radius * zoom; }   // pixels a metre
  function draw() {
    queued = false;
    const dpr = window.devicePixelRatio || 1, w = canvas.clientWidth, h = canvas.clientHeight;
    canvas.width = Math.round(w * dpr); canvas.height = Math.round(h * dpr);
    gl.viewport(0, 0, canvas.width, canvas.height);
    const a = az * Math.PI / 180, e = el * Math.PI / 180, sa = Math.sin(a), ca = Math.cos(a), se = Math.sin(e), ce = Math.cos(e);
    const R = [-sa, ca, 0], T = [-se * ca, -se * sa, ce], D = [ce * ca, ce * sa, se];     // right, up, to the viewer
    const k = scale(), kx = 2 * k / w, ky = 2 * k / h, kz = -0.9 / radius;
    const dot = v => v[0] * middle[0] + v[1] * middle[1] + v[2] * middle[2];
    gl.uniformMatrix4fv(um, false, [R[0]*kx, T[0]*ky, D[0]*kz, 0, R[1]*kx, T[1]*ky, D[1]*kz, 0, R[2]*kx, T[2]*ky, D[2]*kz, 0,
      -dot(R)*kx + 2 * pan[0] / w, -dot(T)*ky + 2 * pan[1] / h, -dot(D)*kz, 1]);
    gl.uniformMatrix3fv(ur, false, [R[0], T[0], D[0], R[1], T[1], D[1], R[2], T[2], D[2]]);
    const c = dark.matches ? { bg: [.078, .098, .122], skin: [.56, .66, .77], ctl: [.94, .58, .29], line: [.03, .05, .07] }
                           : { bg: [.933, .945, .957], skin: [.74, .81, .88], ctl: [.93, .57, .29], line: [.16, .22, .29] };
    gl.clearColor(...c.bg, 1);
    gl.clear(gl.COLOR_BUFFER_BIT | gl.DEPTH_BUFFER_BIT);
    const part = (b, count, color, bias, lit) => {
      gl.bindBuffer(gl.ARRAY_BUFFER, b);
      gl.vertexAttribPointer(ap, 3, gl.FLOAT, false, lit ? 24 : 12, 0);
      if (lit) { gl.enableVertexAttribArray(an); gl.vertexAttribPointer(an, 3, gl.FLOAT, false, 24, 12); }
      else { gl.disableVertexAttribArray(an); gl.vertexAttrib3f(an, 0, 0, 1); }
      gl.uniform3fv(ucolor, color); gl.uniform1f(ubias, bias); gl.uniform1f(ulit, lit);
      if (count) gl.drawArrays(lit ? gl.TRIANGLES : gl.LINES, 0, count);
    };
    part(bskin, skin.length / 6, c.skin, 0, 1);
    part(bflaps, flaps.length / 6, c.ctl, 0.0008, 1);
    if (showLines) part(blines, lines.length / 3, c.line, 0.0016, 0);
    try { sessionStorage.setItem(key, JSON.stringify({ az, el, zoom, pan })); } catch (e) { /* not kept */ }
  }
  const redraw = () => { if (!queued) { queued = true; requestAnimationFrame(draw); } };

  // Drag turns; with Shift, the right button or two fingers it moves; the wheel or a pinch zooms.
  const down = new Map();
  canvas.addEventListener("contextmenu", e => e.preventDefault());
  canvas.addEventListener("pointerdown", e => { canvas.setPointerCapture(e.pointerId); down.set(e.pointerId, [e.clientX, e.clientY]); });
  for (const t of ["pointerup", "pointercancel"]) canvas.addEventListener(t, e => down.delete(e.pointerId));
  const spread = () => { const [a, b] = [...down.values()]; return Math.hypot(a[0] - b[0], a[1] - b[1]) || 1; };
  const zoomBy = f => { const z = Math.min(200, Math.max(0.2, zoom * f)); pan = pan.map(v => v * z / zoom); zoom = z; };
  canvas.addEventListener("pointermove", e => {
    const last = down.get(e.pointerId);
    if (!last) return;
    const dx = e.clientX - last[0], dy = e.clientY - last[1];
    if (down.size === 2) {
      const before = spread();
      down.set(e.pointerId, [e.clientX, e.clientY]);
      zoomBy(spread() / before);
      pan = [pan[0] + dx / 2, pan[1] - dy / 2];
    } else {
      down.set(e.pointerId, [e.clientX, e.clientY]);
      if (e.shiftKey || e.buttons & 2) pan = [pan[0] + dx, pan[1] - dy];
      else { az -= dx * 0.4; el = Math.min(90, Math.max(-90, el + dy * 0.4)); }
    }
    redraw();
  });
  canvas.addEventListener("wheel", e => { e.preventDefault(); zoomBy(Math.exp(-e.deltaY * (e.deltaMode ? 0.05 : 0.0015))); redraw(); }, { passive: false });
  for (const b of document.querySelectorAll("[data-view]"))
    b.addEventListener("click", () => { [az, el] = VIEWS[b.dataset.view]; zoom = 1; pan = [0, 0]; redraw(); });
  const toggle = document.getElementById("lines");
  toggle.addEventListener("click", () => { showLines = !showLines; toggle.setAttribute("aria-pressed", showLines); redraw(); });
  addEventListener("resize", redraw);
  dark.addEventListener("change", redraw);
  draw();
}
</script>
</body>
</html>
]==]
