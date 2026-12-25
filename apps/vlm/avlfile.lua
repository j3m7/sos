-- avlfile.lua: reading AVL's .avl configuration files, and the airfoil camber lines they name.
-- From AVL 3.52 (Mark Drela and Harold Youngren, GPL-2.0-or-later): ainput.f (INPUT, RDLINE),
-- userio.f (GETFLT), airutil.f (READBL, GETCAM, LEFIND, NORMIT), sgutil.f (AKIMA, NRMLIZ) and
-- spline.f. The lattice itself is built by lattice.lua, called here at the same points as AVL
-- calls MAKESURF and SDUPL.
--
-- body.lua, loaded only for a file with a BODY, makes the bodies' nodes (MAKEBODY, BDUPL).

local lattice = require("lattice")

local M = {}

local sqrt, cos, abs = math.sqrt, math.cos, math.abs
local PI = 4.0 * math.atan(1.0)
local DTR = PI / 180.0

-- Splines (spline.f) -------------------------------------------------------------------------

local function trisol(a, b, c, d, i0, kk)
  local last = i0 + kk - 1
  for k = i0 + 1, last do
    local km = k - 1
    c[km] = c[km] / a[km]
    d[km] = d[km] / a[km]
    a[k] = a[k] - b[k] * c[km]
    d[k] = d[k] - b[k] * d[km]
  end
  d[last] = d[last] / a[last]
  for k = last - 1, i0, -1 do
    d[k] = d[k] - c[k] * d[k + 1]
  end
end

-- SPLIND with both ends -999 (zero third derivative), over i0 .. i0+n-1.
local function splind(x, xs, s, i0, n)
  local a, b, c = {}, {}, {}
  local last = i0 + n - 1
  for i = i0 + 1, last - 1 do
    local dsm = s[i] - s[i - 1]
    local dsp = s[i + 1] - s[i]
    b[i] = dsp
    a[i] = 2.0 * (dsm + dsp)
    c[i] = dsm
    xs[i] = 3.0 * ((x[i + 1] - x[i]) * dsm / dsp + (x[i] - x[i - 1]) * dsp / dsm)
  end
  a[i0], c[i0] = 1.0, 1.0
  xs[i0] = 2.0 * (x[i0 + 1] - x[i0]) / (s[i0 + 1] - s[i0])
  b[last], a[last] = 1.0, 1.0
  xs[last] = 2.0 * (x[last] - x[last - 1]) / (s[last] - s[last - 1])
  if n == 2 then
    b[last], a[last] = 1.0, 2.0
    xs[last] = 3.0 * (x[last] - x[last - 1]) / (s[last] - s[last - 1])
  end
  trisol(a, b, c, xs, i0, n)
end

local function segspl(x, xs, s, n)
  if s[1] == s[2] then error("SEGSPL: first input point duplicated") end
  if s[n] == s[n - 1] then error("SEGSPL: last input point duplicated") end
  local iseg0 = 1
  for iseg = 2, n - 2 do
    if s[iseg] == s[iseg + 1] then
      splind(x, xs, s, iseg0, iseg - iseg0 + 1)
      iseg0 = iseg + 1
    end
  end
  splind(x, xs, s, iseg0, n - iseg0 + 1)
end

-- The interval i with s[i-1] <= ss < s[i], and the cubic's two coefficients there.
local function interval(ss, x, xs, s, n)
  local ilow, i = 1, n
  while i - ilow > 1 do
    local imid = (i + ilow) // 2
    if ss < s[imid] then i = imid else ilow = imid end
  end
  local ds = s[i] - s[i - 1]
  local t = (ss - s[i - 1]) / ds
  local cx1 = ds * xs[i - 1] - x[i] + x[i - 1]
  local cx2 = ds * xs[i] - x[i] + x[i - 1]
  return i, ds, t, cx1, cx2
end

local function seval(ss, x, xs, s, n)
  local i, _, t, cx1, cx2 = interval(ss, x, xs, s, n)
  return t * x[i] + (1.0 - t) * x[i - 1] + (t - t * t) * ((1.0 - t) * cx1 - t * cx2)
end

local function deval(ss, x, xs, s, n)
  local i, ds, t, cx1, cx2 = interval(ss, x, xs, s, n)
  local d = x[i] - x[i - 1] + (1.0 - 4.0 * t + 3.0 * t * t) * cx1 + t * (3.0 * t - 2.0) * cx2
  return d / ds
end

local function d2val(ss, x, xs, s, n)
  local _, ds, t, cx1, cx2 = interval(ss, x, xs, s, n)
  local d = (6.0 * t - 4.0) * cx1 + (6.0 * t - 2.0) * cx2
  return d / (ds * ds)
end

-- AVL's SINVRT: keeps the last iterate when Newton fails.
local function sinvrt(si, xi, x, xs, s, n)
  for _ = 1, 10 do
    local res = seval(si, x, xs, s, n) - xi
    local resp = deval(si, x, xs, s, n)
    local ds = -res / resp
    si = si + ds
    if abs(ds / (s[n] - s[1])) < 1.0e-5 then return si end
  end
  print("SINVRT: spline inversion failed.  Continuing...")
  return si
end

-- sgutil.f -----------------------------------------------------------------------------------

-- Akima interpolation of y(x) at xx over x[1..n] (x monotonic): the value and the slope.
function M.akima(x, y, n, xx)
  if x[1] == x[n] then return y[1], 0.0 end
  local xordr = 1.0
  if x[1] > x[n] then xordr = -1.0 end
  local ibot, itop = 1, n
  local xxo = xx * xordr
  local i, nstep
  repeat
    nstep = (itop - ibot) // 2
    i = ibot + nstep
    local xo = x[i] * xordr
    if xxo >= xo then ibot = i end
    if xxo < xo then itop = i end
  until nstep == 0
  local d1, d2, d3, d4, d5
  local function slope(k)
    if k - 1 >= 1 and k <= n then return (y[k] - y[k - 1]) / (x[k] - x[k - 1]) end
  end
  d1, d2, d3, d4, d5 = slope(i - 1), slope(i), slope(i + 1), slope(i + 2), slope(i + 3)
  if n == 2 then d2 = d3 end
  if i + 2 > n then d4 = 2.0 * d3 - d2 end
  if i + 3 > n then d5 = 2.0 * d4 - d3 end
  if i - 1 < 1 then d2 = 2.0 * d3 - d4 end
  if i - 2 < 1 then d1 = 2.0 * d2 - d3 end
  local a, b = abs(d4 - d3), abs(d2 - d1)
  if a + b == 0.0 then a, b = 1.0, 1.0 end
  local t1 = (a * d2 + b * d3) / (a + b)
  a, b = abs(d5 - d4), abs(d3 - d2)
  if a + b == 0.0 then a, b = 1.0, 1.0 end
  local t2 = (a * d3 + b * d4) / (a + b)
  if xx == x[i + 1] then return y[i + 1], t2 end
  local xint = x[i + 1] - x[i]
  local xdif = xx - x[i]
  local p0, p1 = y[i], t1
  local p2 = (3.0 * d3 - 2.0 * t1 - t2) / xint
  local p3 = (t1 + t2 - 2.0 * d3) / (xint * xint)
  local yy = p0 + xdif * (p1 + xdif * (p2 + xdif * p3))
  local slp = p1 + xdif * (2.0 * p2 + xdif * (3.0 * p3))
  return yy, slp
end

local function nrmliz(n, x)
  if n <= 1 then return end
  local dx = x[n] - x[1]
  if dx == 0.0 then dx = 1.0 end
  local x1 = x[1]
  for i = 1, n do x[i] = (x[i] - x1) / dx end
end

-- airutil.f ----------------------------------------------------------------------------------

-- Camber line yc(xc) and thickness tc(xc) at nc cosine-spaced points of the airfoil (x, y),
-- normalized to unit chord if lnorm (GETCAM).
local function getcam(x, y, n, nc, lnorm)
  local s, xp, yp = {}, {}, {}
  s[1] = 0.0
  for i = 2, n do
    local dx, dy = x[i] - x[i - 1], y[i] - y[i - 1]
    s[i] = s[i - 1] + sqrt(dx * dx + dy * dy)
  end
  segspl(x, xp, s, n)
  segspl(y, yp, s, n)
  -- LEFIND
  local i = 2
  while i <= n and not (x[i] > x[i - 1]) do i = i + 1 end
  if i > n then i = n + 1 end
  local sle = s[i - 1]
  local sref = s[n] - s[1]
  local found = false
  for _ = 1, 20 do
    local res = deval(sle, x, xp, s, n)
    local resp = d2val(sle, x, xp, s, n)
    local dsle = -res / resp
    sle = sle + dsle
    if abs(dsle) / sref < 1.0e-5 then found = true break end
  end
  if not found then
    print("** LEFIND: Leading edge not found.  Continuing...")
    sle = s[i - 1]
  end
  if lnorm then
    local xle = seval(sle, x, xp, s, n)
    local xte = 0.5 * (x[1] + x[n])
    local dnorm = 1.0 / (xte - xle)
    for k = 1, n do
      x[k] = (x[k] - xle) * dnorm
      y[k] = y[k] * dnorm
      s[k] = s[k] * dnorm
    end
    sle = sle * dnorm
  end
  local xle = seval(sle, x, xp, s, n)
  local yle = seval(sle, y, yp, s, n)
  local xte = 0.5 * (x[1] + x[n])
  local xc, yc, tc = { xle }, { yle }, { 0.0 }
  local su, sl = sle - 0.01, sle + 0.01
  local fnc1 = nc - 1
  for k = 2, nc do
    local xout = xle + (xte - xle) * 0.5 * (1.0 - cos(PI * (k - 1) / fnc1))
    su = sinvrt(su, xout, x, xp, s, n)
    local yu = seval(su, y, yp, s, n)
    sl = sinvrt(sl, xout, x, xp, s, n)
    local yl = seval(sl, y, yp, s, n)
    xc[k] = xout
    yc[k] = 0.5 * (yu + yl)
    tc[k] = yu - yl
  end
  return xc, yc, tc
end
M.getcam = getcam

-- Numbers on a line, as Fortran's list-directed read sees them: separated by blanks or commas.
local function numbers(line)
  local t = {}
  for tok in line:gmatch("[^%s,]+") do t[#t + 1] = tok end
  return t
end

local function tonum(tok)
  if not tok then return nil end
  return tonumber((tok:gsub("[dD]", "e")))
end

-- GETFLT: up to nmax numbers from line; nil when one of them isn't a number.
local function getflt(line, nmax)
  line = line:match("^[^!]*")
  local toks = numbers(line)
  local r = {}
  for k = 1, math.min(#toks, nmax) do
    local v = tonum(toks[k])
    if not v then return nil end
    r[k] = v
  end
  return r
end
M.getflt = getflt

-- READ(LINE,*) of n numbers: nil unless the first n tokens are numbers.
local function readn(line, n)
  local toks = numbers(line)
  local r = {}
  for k = 1, n do
    local v = tonum(toks[k])
    if not v then return nil end
    r[k] = v
  end
  return r
end

-- READBL for one airfoil: x, y, n from a coordinate file (name line optional); nil if unreadable.
local function readbl(text)
  local lines = {}
  for l in (text .. "\n"):gmatch("([^\n]*)\n") do lines[#lines + 1] = l:gsub("\r$", "") end
  local k = 1
  local first = lines[1] or ""
  if first:sub(1, 80):find("[^0-9%-%+%.,EDed ]") then
    k = 2
    local hdr = getflt(lines[2] or "", 4)
    if not hdr then return nil end
    if #hdr >= 4 then k = 3 end
  end
  local x, y = {}, {}
  local pend = {}
  for li = k, #lines do
    local toks = numbers(lines[li])
    for _, tok in ipairs(toks) do
      if #pend < 2 then
        local v = tonum(tok)
        if not v then return nil end
        pend[#pend + 1] = v
      end
    end
    if #pend == 2 then
      if pend[1] == 999.0 then break end
      x[#x + 1], y[#y + 1] = pend[1], pend[2]
      pend = {}
    end
  end
  local n = #x
  if n == 0 then return nil end
  local area = 0.0
  for i = 1, n - 1 do
    local rx, ry = x[i + 1] + x[i], y[i + 1] + y[i]
    local dx, dy = x[i + 1] - x[i], y[i + 1] - y[i]
    area = area + 0.25 * (rx * dy - ry * dx)
  end
  if area < 0.0 then
    for i = 1, n // 2 do
      local j = n - i + 1
      x[i], x[j] = x[j], x[i]
      y[i], y[j] = y[j], y[i]
    end
  end
  return x, y, n
end

-- AFIL's last place to look: the shared airfoil database (airfoils/DESIGN.md §5), by name, with
-- or without ".dat"; nil when the module isn't installed or the database hasn't the airfoil.
local has_db, airfoil = pcall(require, "airfoil")
local function from_database(name)
  if not has_db then return nil end
  local key = name:match("([^/]*)$"):gsub("%.[dD][aA][tT]$", "")
  if not airfoil.name(key) then return nil end
  local text = airfoil.read and airfoil.read(airfoil.path(key:lower()))
  return text
end

-- The configuration --------------------------------------------------------------------------

-- A new, empty configuration: the globals AVL's INPUT and DEFINI set.
local function new()
  return {
    nsurf = 0, nstrip = 0, nvor = 0, ncontrol = 0, ndesign = 0, nbody = 0,
    dname = {}, gname = {}, lvisc = false,
    vrcorec = 0.0, vrcorew = 2.0, srcore = 1.0, saxfr = 0.25,
    surf = {}, strip = {}, vor = {}, body = {},
    warnings = {},
  }
end

local function warn(g, msg)
  g.warnings[#g.warnings + 1] = msg
end

-- A section's camber slope from a NACA 4-digit designator (3.52's ainput.f).
local function naca_section(sec, ides, xfmin, xfmax)
  local icam = ides // 1000
  local ipos = (ides - 1000 * icam) // 100
  local ithk = ides - 1000 * icam - 100 * ipos
  local c, p, t = icam / 100.0, ipos / 10.0, ithk / 100.0
  local n = 50
  local xa, sa, ta = {}, {}, {}
  for i = 1, n do
    local xf = xfmin + (xfmax - xfmin) * (i - 1) / (n - 1)
    local slp
    if xf < p then
      slp = c * 2.0 * (p - xf) / (p * p)
    elseif xf > p then
      local q = 1.0 - p
      slp = c * 2.0 * (p - xf) / (q * q)
    else
      slp = 0
    end
    local xf2 = xf * xf
    local thk = (0.29690 * sqrt(xf) - 0.12600 * xf - 0.35160 * xf2 + 0.28430 * (xf2 * xf)
      - 0.10150 * (xf2 * xf2)) * t * 10.0
    xa[i], sa[i], ta[i] = xf, slp, thk
  end
  nrmliz(n, xa)
  sec.nasec, sec.xasec, sec.sasec, sec.tasec = n, xa, sa, ta
end

-- A section's camber slope from airfoil coordinates (AIRF and AFIL).
local function airfoil_section(sec, xb, yb, nb, xfmin, xfmax)
  local nin = 50
  local xin, yin, tin = getcam(xb, yb, nb, nin, true)
  local xa, sa, ta = {}, {}, {}
  for i = 1, nin do
    local xf = xfmin + (xfmax - xfmin) * (i - 1) / (nin - 1)
    xa[i] = xin[1] + xf * (xin[nin] - xin[1])
    local _, slope = M.akima(xin, yin, nin, xa[i])
    sa[i] = slope
    ta[i] = M.akima(xin, tin, nin, xa[i])
  end
  nrmliz(nin, xa)
  sec.nasec, sec.xasec, sec.sasec, sec.tasec = nin, xa, sa, ta
end

-- Optional x/c limits after an airfoil keyword.
local function xflimits(line)
  local ib = line:find(" ")
  if not ib or ib >= #line - 2 then return 0.0, 1.0 end
  local r = getflt(line:sub(ib), 2)
  if not r or #r < 2 then return 0.0, 1.0 end
  return math.max(0.0, r[1]), math.min(1.0, r[2])
end

-- File name on a line, in double quotes or the whole line.
local function filename(line)
  local q1 = line:find('"', 1, true)
  if not q1 then return line end
  local q2 = line:find('"', q1 + 1, true)
  if not q2 or q2 == q1 + 1 then return nil end
  return line:sub(q1 + 1, q2 - 1)
end

-- Reads the polar line of CDCL, ordering its points by CL.
local function cdcl_points(line)
  local r = readn(line, 6)
  if not r then return nil end
  local clx, cdx = { r[1], r[3], r[5] }, { r[2], r[4], r[6] }
  local lmax, lmin = 1, 1
  for l = 2, 3 do
    if clx[l] > clx[lmax] then lmax = l end
    if clx[l] < clx[lmin] then lmin = l end
  end
  local lmid = 6 - (lmin + lmax)
  return { clx[lmin], cdx[lmin], clx[lmid], cdx[lmid], clx[lmax], cdx[lmax] }
end

-- Parses the text of a .avl file. read(path) returns another file's contents (for AFIL);
-- dir is the .avl file's directory, tried after the name as given. Returns the configuration
-- with its lattice built, or nil and a message.
function M.parse(text, read, dir)
  local g = new()
  local lines = {}
  for l in (text .. "\n"):gmatch("([^\n]*)\n") do lines[#lines + 1] = l:gsub("\r$", "") end
  local iline = 0

  -- RDLINE: the next significant line, its comment cut off; "EOF " at the end.
  local function rdline()
    while true do
      iline = iline + 1
      local l = lines[iline]
      if not l then return "EOF " end
      local c = l:sub(1, 1)
      if c ~= "!" and c ~= "#" and l:find("%S") then
        l = l:match("^%s*(.-)%s*$")
        local kexl = l:find("!", 1, true)
        if kexl and kexl > 1 then l = l:sub(1, kexl - 1):match("^(.-)%s*$") end
        return l
      end
    end
  end

  local function fail(msg)
    return nil, ("** %s on line %d"):format(msg or "Read error", iline)
  end

  g.title = rdline()
  local r = readn(rdline(), 1)
  if not r then return fail() end
  g.mach0 = r[1]
  r = readn(rdline(), 3)
  if not r then return fail() end
  local iysym, izsym = math.floor(r[1]), math.floor(r[2])
  g.iysym = iysym > 0 and 1 or (iysym < 0 and -1 or 0)
  g.izsym = izsym > 0 and 1 or (izsym < 0 and -1 or 0)
  g.zsym, g.ysym = r[3], 0.0
  r = readn(rdline(), 3)
  if not r then return fail() end
  g.sref, g.cref, g.bref = r[1], r[2], r[3]
  if g.sref <= 0 then g.sref = 1.0 end
  if g.cref <= 0 then g.cref = 1.0 end
  if g.bref <= 0 then g.bref = 1.0 end
  r = readn(rdline(), 3)
  if not r then return fail() end
  g.xyzref0 = { r[1], r[2], r[3] }
  local line = rdline()
  r = readn(line, 1)
  g.cdref0 = 0.0
  if r then
    g.cdref0 = r[1]
    line = rdline()
  end

  -- An airfoil or body file's coordinates (AFIL, BFIL): x, y, n; nil and the name without one.
  local function coordinates()
    local name = filename(rdline())
    local data = name and read(name)
    if not data and name and dir then data = read(dir .. "/" .. name) end
    if not data and name then data = from_database(name) end
    if data then
      local xb, yb, nb = readbl(data)
      if xb then return xb, yb, nb end
    end
    return nil, tostring(name)
  end

  local s, sec, body                 -- the active surface, section and body
  local clcdsrf = { 0, 0, 0, 0, 0, 0 }

  local function finish()
    if s then
      local ok, err = lattice.makesurf(g, s)
      if not ok then return err end
      if s.ldupl then lattice.sdupl(g, s, s.ydupl, "YDUP") end
      s, sec = nil, nil
    end
    if body then
      if body.ldupl and body.ydupl == 0.0 and body.xyztran[2] == 0.0 then
        return "Cannot duplicate body on symmetry plane: " .. body.title
      end
      if body.xbod then
        local bodies = require("body")
        g.nbody = g.nbody + 1
        g.body[g.nbody] = body
        bodies.makebody(g, body, M.akima)
        if body.ldupl then bodies.bdupl(g, body, body.ydupl, "YDUP") end
      else
        warn(g, "body " .. body.title .. " has no shape (BFIL): left out")
      end
      body = nil
    end
  end

  while true do
    local keywd = line:sub(1, 4):upper()
    local again = false               -- the next line was read already (AIRF)
    if keywd == "CORE" then
      r = getflt(rdline(), 3)
      if not r or #r < 3 then return fail() end
      g.vrcorec, g.vrcorew, g.srcore = r[1], r[2], r[3]
    elseif keywd == "EOF " then
      local err = finish()
      if err then return nil, err end
      break
    elseif keywd == "SURF" then
      local err = finish()
      if err then return nil, err end
      g.nsurf = g.nsurf + 1
      s = {
        index = g.nsurf, lncomp = g.nsurf, ldupl = false,
        lfwake = true, lfalbe = true, lfload = true, lrange = true,
        xyzscal = { 1.0, 1.0, 1.0 }, xyztran = { 0.0, 0.0, 0.0 }, addinc = 0.0,
        sections = {},
      }
      clcdsrf = { 0, 0, 0, 0, 0, 0 }
      s.title = rdline()
      r = getflt(rdline(), 4)
      if not r or #r < 2 then return fail() end
      s.nvc = math.floor(r[1] + 0.001)
      s.cspace = r[2]
      if #r >= 4 then
        s.nvs = math.floor(r[3] + 0.001)
        s.sspace = r[4]
      else
        s.nvs, s.sspace = 0, 0.0
      end
      g.surf[g.nsurf] = s
    elseif keywd == "BODY" then
      local err = finish()
      if err then return nil, err end
      body = { title = rdline(), ldupl = false, xyzscal = { 1.0, 1.0, 1.0 },
        xyztran = { 0.0, 0.0, 0.0 } }
      r = readn(rdline(), 2)
      if not r or r[1] < 2 then return fail() end
      body.nvb, body.bspace = math.floor(r[1]), r[2]
    elseif keywd == "YDUP" then
      if not s and not body then
        warn(g, ("line %d misplaced: %s"):format(iline, line))
      else
        r = readn(rdline(), 1)
        if not r then return fail() end
        local o = s or body
        o.ydupl, o.ldupl = r[1], true
        if g.iysym ~= 0 and r[1] == 0.0 then
          return nil, "Redundant y-symmetry specifications: IYSYM /= 0 and YDUPLICATE 0.0"
        end
      end
    elseif keywd == "INDE" or keywd == "COMP" then
      if not s then
        warn(g, ("line %d misplaced: %s"):format(iline, line))
      else
        r = readn(rdline(), 1)
        if not r then return fail() end
        s.lncomp = math.floor(r[1])
      end
    elseif keywd == "SCAL" or keywd == "TRAN" then
      if not s and not body then
        warn(g, ("line %d misplaced: %s"):format(iline, line))
      else
        r = readn(rdline(), 3)
        if not r then return fail() end
        local o = s or body
        if keywd == "SCAL" then o.xyzscal = r else o.xyztran = r end
      end
    elseif keywd == "ANGL" or keywd == "AINC" then
      if not s and not body then
        warn(g, ("line %d misplaced: %s"):format(iline, line))
      else
        r = readn(rdline(), 1)
        if not r then return fail() end
        if s then s.addinc = r[1] * DTR end
      end
    elseif keywd == "NOWA" or keywd == "NOAL" or keywd == "NOLO" then
      if not s then
        warn(g, ("line %d misplaced: %s"):format(iline, line))
      elseif keywd == "NOWA" then
        s.lfwake = false
      elseif keywd == "NOAL" then
        s.lfalbe = false
      else
        s.lfload = false
      end
    elseif keywd == "BSEC" then
      -- read, and used nowhere, in AVL too
      if not body then warn(g, ("line %d misplaced: %s"):format(iline, line)) end
      rdline()
    elseif keywd == "BFIL" then
      if not body then
        warn(g, ("line %d misplaced: %s"):format(iline, line))
      else
        local xb, yb, nb = coordinates()
        if not xb or nb <= 2 then
          warn(g, ("body file not found or not read: %s; body %s left out"):format(
            xb and "too few points" or yb, body.title))
          body = nil
        else
          body.xbod, body.ybod, body.tbod = getcam(xb, yb, nb, 50, false)
        end
      end
    elseif keywd == "SECT" then
      if not s then
        warn(g, ("line %d misplaced: %s"):format(iline, line))
      else
        r = getflt(rdline(), 7)
        if not r or #r < 5 then return fail() end
        sec = {
          xyzle = { r[1], r[2], r[3] }, chord = r[4], ainc = r[5] * DTR,
          nspan = 0, sspace = 0.0,
          nasec = 2, xasec = { 0.0, 1.0 }, sasec = { 0.0, 0.0 }, tasec = { 0.0, 0.0 },
          clcd = { table.unpack(clcdsrf) }, controls = {}, designs = {}, claf = 1.0,
        }
        if #r >= 7 then
          sec.nspan = math.floor(r[6] + 0.001)
          sec.sspace = r[7]
        end
        s.sections[#s.sections + 1] = sec
      end
    elseif keywd == "NACA" then
      if not s or not sec then
        warn(g, ("line %d misplaced: %s"):format(iline, line))
      else
        local xfmin, xfmax = xflimits(line)
        if xfmin > 0.01 or xfmax < 0.99 then s.lrange = false end
        r = readn(rdline(), 1)
        if not r then return fail() end
        naca_section(sec, math.floor(r[1]), xfmin, xfmax)
      end
    elseif keywd == "AIRF" then
      if not s or not sec then
        warn(g, ("line %d misplaced: %s"):format(iline, line))
      else
        local xfmin, xfmax = xflimits(line)
        if xfmin > 0.01 or xfmax < 0.99 then s.lrange = false end
        local xb, yb = {}, {}
        while true do
          line = rdline()
          local p = getflt(line, 2)
          if not p or #p < 2 then break end
          xb[#xb + 1], yb[#yb + 1] = p[1], p[2]
        end
        airfoil_section(sec, xb, yb, #xb, xfmin, xfmax)
        again = true
      end
    elseif keywd == "AFIL" then
      if not s or not sec then
        warn(g, ("line %d misplaced: %s"):format(iline, line))
      else
        local xfmin, xfmax = xflimits(line)
        if xfmin > 0.01 or xfmax < 0.99 then s.lrange = false end
        local xb, yb, nb = coordinates()
        if not xb then
          warn(g, ("airfoil file not found: %s; using zero camber"):format(yb))
          local xa, sa, ta = {}, {}, {}
          for i = 1, 50 do xa[i], sa[i], ta[i] = (i - 1) / 49, 0.0, 0.0 end
          sec.nasec, sec.xasec, sec.sasec, sec.tasec = 50, xa, sa, ta
        else
          airfoil_section(sec, xb, yb, nb, xfmin, xfmax)
        end
      end
    elseif keywd == "CDCL" then
      if not s and not sec then
        warn(g, ("line %d misplaced: %s"):format(iline, line))
      else
        local p = cdcl_points(rdline())
        if not p then return fail() end
        if sec then sec.clcd = p else clcdsrf = p end
        g.lvisc = true
      end
    elseif keywd == "CLAF" then
      if not s or not sec then
        warn(g, ("line %d misplaced: %s"):format(iline, line))
      else
        r = readn(rdline(), 1)
        if not r then return fail() end
        sec.claf = r[1]
        if sec.claf <= 0.0 or sec.claf >= 2.0 then
          warn(g, "dCL/da factor must be in the range 0..2 -- setting factor to 1.0")
          sec.claf = 1.0
        end
      end
    elseif keywd == "CONT" or keywd == "DESI" then
      if not s or not sec then
        warn(g, ("line %d misplaced: %s"):format(iline, line))
      else
        local l = rdline()
        local name = l:match("^(%S+)")
        if not name then return fail("Bad control declaration") end
        local names = keywd == "CONT" and g.dname or g.gname
        local idx
        for n = 1, #names do
          if names[n] == name then idx = n break end
        end
        if not idx then
          idx = #names + 1
          names[idx] = name
        end
        local nin = keywd == "CONT" and 6 or 1
        r = getflt(l:sub(#name + 1, 120), nin)
        if not r then return fail("Bad control data") end
        if keywd == "CONT" then
          g.ncontrol = #names
          sec.controls[#sec.controls + 1] = {
            index = idx, gain = r[1] or 1.0, xhinge = r[2] or 0.0,
            vhinge = #r >= 5 and { r[3], r[4], r[5] } or { 0.0, 0.0, 0.0 },
            refl = r[6] or 1.0,
          }
        else
          g.ndesign = #names
          sec.designs[#sec.designs + 1] = { index = idx, gain = r[1] or 1.0 }
        end
      end
    else
      warn(g, ("line %d ignored: %s"):format(iline, line))
    end
    if not again then line = rdline() end
  end
  return g
end

-- Reads a .avl file through read(path) (files/fs.lua's).
function M.load(path, read)
  local text, err = read(path)
  if not text then return nil, ("** Open error on file: %s (%s)"):format(path, tostring(err)) end
  local dir = path:match("^(.*)/[^/]*$")
  return M.parse(text, read, dir)
end

return M
