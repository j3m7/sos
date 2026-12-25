-- lattice.lua: the vortex lattice of each surface, its mirror images and its normal vectors.
-- From AVL 3.52 (Mark Drela and Harold Youngren, GPL-2.0-or-later): amake.f (MAKESURF, SDUPL,
-- ENCALC) and sgutil.f (SPACER, CSPACER).
--
-- Strips and vortices are numbered as in AVL and kept in parallel arrays (g.strip.*[j],
-- g.vor.*[i]); per control variable n, g.strip.vhinge[n][j] and friends, g.vor.dcontrol[n][i].

local avlfile                       -- required lazily: avlfile requires this module

local M = {}

local sqrt, sin, cos, atan, abs = math.sqrt, math.sin, math.cos, math.atan, math.abs
local PI = 4.0 * math.atan(1.0)
local DTR = PI / 180.0
local KCMAX, KSMAX = 50, 500

-- Spacing fractions x[1..n] for a spacing parameter (SPACER).
local function spacer(n, pspace)
  local spi = 3.1415926535
  local pabs = abs(pspace)
  local nabs = math.floor(pabs) + 1
  local pequ, pcos, psin
  if nabs == 2 then
    pequ, pcos, psin = 0.0, 2.0 - pabs, pabs - 1.0
  elseif nabs == 3 or nabs == 4 then
    pequ, pcos, psin = pabs - 2.0, 0.0, 3.0 - pabs
  else
    pequ, pcos, psin = 1.0 - pabs, pabs, 0.0
  end
  local x = {}
  for k = 1, n do
    local frac = (k - 1) / (n - 1)
    local theta = frac * spi
    if pspace >= 0.0 then
      x[k] = pequ * frac + pcos * (1.0 - cos(theta)) / 2.0 + psin * (1.0 - cos(theta / 2.0))
    end
    if pspace <= 0.0 then
      x[k] = pequ * frac + pcos * (1.0 - cos(theta)) / 2.0 + psin * sin(theta / 2.0)
    end
  end
  return x
end
M.spacer = spacer

-- Chordwise fractions of panel edges, vortices, sources and control points (CSPACER).
local function cspacer(nvc, cspace, claf)
  local acsp = abs(cspace)
  local ncsp = math.floor(acsp)
  local f0, f1, f2
  if ncsp == 0 then
    f0, f1, f2 = 1.0 - acsp, acsp, 0.0
  elseif ncsp == 1 then
    f0, f1, f2 = 0.0, 2.0 - acsp, acsp - 1.0
  else
    f0, f1, f2 = acsp - 2.0, 0.0, 3.0 - acsp
  end
  local dth1 = PI / (4 * nvc + 2)
  local dth2 = 0.5 * PI / (4 * nvc + 1)
  local dxc0 = 1.0 / (4 * nvc)
  local xpt, xvr, xsr, xcp = {}, {}, {}, {}
  for ivc = 1, nvc do
    local xc0 = (4 * ivc - 4) * dxc0
    local xpt0 = xc0
    local xvr0 = xc0 + dxc0
    local xsr0 = xc0 + 2.0 * dxc0
    local xcp0 = xc0 + dxc0 + 2.0 * dxc0 * claf
    local th1 = (4 * ivc - 3) * dth1
    local xpt1 = 0.5 * (1.0 - cos(th1))
    local xvr1 = 0.5 * (1.0 - cos(th1 + dth1))
    local xsr1 = 0.5 * (1.0 - cos(th1 + 2.0 * dth1))
    local xcp1 = 0.5 * (1.0 - cos(th1 + dth1 + 2.0 * dth1 * claf))
    local xpt2, xvr2, xsr2, xcp2
    if cspace > 0.0 then
      local th2 = (4 * ivc - 3) * dth2
      xpt2 = 1.0 - cos(th2)
      xvr2 = 1.0 - cos(th2 + dth2)
      xsr2 = 1.0 - cos(th2 + 2.0 * dth2)
      xcp2 = 1.0 - cos(th2 + dth2 + 2.0 * dth2 * claf)
    else
      local th2 = (4 * ivc - 4) * dth2
      xpt2 = sin(th2)
      xvr2 = sin(th2 + dth2)
      xsr2 = sin(th2 + 2.0 * dth2)
      xcp2 = sin(th2 + dth2 + 2.0 * dth2 * claf)
    end
    xpt[ivc] = f0 * xpt0 + f1 * xpt1 + f2 * xpt2
    xvr[ivc] = f0 * xvr0 + f1 * xvr1 + f2 * xvr2
    xsr[ivc] = f0 * xsr0 + f1 * xsr1 + f2 * xsr2
    xcp[ivc] = f0 * xcp0 + f1 * xcp1 + f2 * xcp2
  end
  xpt[1] = 0.0
  xpt[nvc + 1] = 1.0
  return xpt, xvr, xsr, xcp
end
M.cspacer = cspacer

-- The arrays of a configuration, made on first use.
local STRIP = { "rle1x", "rle1y", "rle1z", "chord1", "rle2x", "rle2y", "rle2z", "chord2",
  "rlex", "rley", "rlez", "chord", "wstrip", "tanle", "tante", "ainc", "clcd", "lviscstrp",
  "ijfrst", "nvstrp", "lssurf", "essx", "essy", "essz", "ensy", "ensz", "xsref", "ysref",
  "zsref", "lstripoff", "ainc_g", "vhx", "vhy", "vhz", "vrefl", "phx", "phy", "phz",
  "isec", "fsec" }
local VOR = { "rv1x", "rv1y", "rv1z", "rv2x", "rv2y", "rv2z", "rvx", "rvy", "rvz", "rcx", "rcy",
  "rcz", "slopec", "slopev", "dxv", "chordv", "lvcomp", "lvnc", "lvalbe", "dcontrol",
  "encx", "ency", "encz", "envx", "envy", "envz", "enc_d", "env_d", "enc_g", "env_g" }

local function arrays(g)
  for _, k in ipairs(STRIP) do g.strip[k] = g.strip[k] or {} end
  for _, k in ipairs(VOR) do g.vor[k] = g.vor[k] or {} end
end

-- A per-variable array t[n][...], made on demand.
local function per(t, n)
  local a = t[n]
  if not a then
    a = {}
    t[n] = a
  end
  return a
end

-- Spanwise node positions ypt and control-point positions ycp along the y-z trace, and the
-- node of each section (MAKESURF's first part). Returns nil and a message when the sections
-- can't be matched by nodes.
local function spanwise(s, secs, nsec)
  local yzlen = { 0.0 }
  for isec = 2, nsec do
    local dy = secs[isec].xyzle[2] - secs[isec - 1].xyzle[2]
    local dz = secs[isec].xyzle[3] - secs[isec - 1].xyzle[3]
    yzlen[isec] = yzlen[isec - 1] + sqrt(dy * dy + dz * dz)
  end
  local ypt, ycp, iptloc = { yzlen[1] }, {}, { 1 }
  local nvs = s.nvs
  if nvs > KSMAX then nvs = KSMAX end
  if s.nvs == 0 then
    nvs = 0
    for isec = 1, nsec - 1 do nvs = nvs + secs[isec].nspan end
    if nvs > KSMAX then return nil, "MAKESURF: too many spanwise vortices" end
    nvs = 0
    for isec = 1, nsec - 1 do
      local dyzlen = yzlen[isec + 1] - yzlen[isec]
      local nvint = secs[isec].nspan
      local fspace = spacer(2 * nvint + 1, secs[isec].sspace)
      for n = 1, nvint do
        local ivs = nvs + n
        ycp[ivs] = ypt[nvs + 1] + dyzlen * fspace[2 * n]
        ypt[ivs + 1] = ypt[nvs + 1] + dyzlen * fspace[2 * n + 1]
      end
      iptloc[isec + 1] = nvs + nvint + 1
      nvs = nvs + nvint
    end
    return ypt, ycp, iptloc
  end
  local fspace = spacer(2 * nvs + 1, s.sspace)
  for ivs = 1, nvs do
    ycp[ivs] = yzlen[1] + (yzlen[nsec] - yzlen[1]) * fspace[2 * ivs]
    ypt[ivs + 1] = yzlen[1] + (yzlen[nsec] - yzlen[1]) * fspace[2 * ivs + 1]
  end
  local npt = nvs + 1
  for isec = 2, nsec - 1 do
    local yptloc = 1.0e9
    iptloc[isec] = 1
    for ipt = 1, npt do
      local yptdel = abs(yzlen[isec] - ypt[ipt])
      if yptdel < yptloc then
        yptloc = yptdel
        iptloc[isec] = ipt
      end
    end
  end
  iptloc[1] = 1
  iptloc[nsec] = npt
  -- fudge the spacing so that nodes fall exactly on the interior sections
  for isec = 2, nsec - 1 do
    for side = 0, 1 do
      local ipt1, ipt2 = iptloc[isec - 1 + side], iptloc[isec + side]
      if ipt1 == ipt2 then
        return nil, ("Cannot adjust spanwise spacing at section %d, on surface %s: "
          .. "insufficient number of spanwise vortices"):format(isec, s.title)
      end
      local ypt1 = ypt[ipt1]
      local y0, yscale
      if side == 0 then
        y0 = yzlen[isec - 1]
        yscale = (yzlen[isec] - yzlen[isec - 1]) / (ypt[ipt2] - ypt[ipt1])
      else
        y0 = yzlen[isec]
        yscale = (ypt[ipt2] - yzlen[isec]) / (ypt[ipt2] - ypt[ipt1])
      end
      for ipt = ipt1, ipt2 - 1 do ypt[ipt] = y0 + yscale * (ypt[ipt] - ypt1) end
      for ivs = ipt1, ipt2 - 1 do ycp[ivs] = y0 + yscale * (ycp[ivs] - ypt1) end
    end
  end
  return ypt, ycp, iptloc
end

-- Control variable n's hinge on one strip (MAKESURF's control loop body).
local function strip_control(g, s, j, n, cl, cr, ctx)
  local st = g.strip
  local secl, secr = ctx.secl, ctx.secr
  local fc, scal = ctx.fc, s.xyzscal
  local gainda = cl.gain * (1.0 - fc) + cr.gain * fc
  local xhd = ctx.chordl * cl.xhinge * (1.0 - fc) + ctx.chordr * cr.xhinge * fc
  local xled, xted
  if xhd >= 0.0 then
    xled, xted = xhd, st.chord[j]
  else
    xled, xted = 0.0, -xhd
  end
  local vhx = cl.vhinge[1] * scal[1]
  local vhy = cl.vhinge[2] * scal[2]
  local vhz = cl.vhinge[3] * scal[3]
  local vsq = vhx * vhx + vhy * vhy + vhz * vhz
  if vsq == 0.0 then
    vhx = secr.xyzle[1] + abs(ctx.chordr * cr.xhinge) - secl.xyzle[1] - abs(ctx.chordl * cl.xhinge)
    vhy = secr.xyzle[2] - secl.xyzle[2]
    vhz = secr.xyzle[3] - secl.xyzle[3]
    vhx = vhx * scal[1]
    vhy = vhy * scal[2]
    vhz = vhz * scal[3]
    vsq = vhx * vhx + vhy * vhy + vhz * vhz
  end
  local vmod = sqrt(vsq)
  per(st.vhx, n)[j] = vhx / vmod
  per(st.vhy, n)[j] = vhy / vmod
  per(st.vhz, n)[j] = vhz / vmod
  per(st.vrefl, n)[j] = cl.refl
  if xhd >= 0.0 then
    per(st.phx, n)[j] = st.rlex[j] + xhd
  else
    per(st.phx, n)[j] = st.rlex[j] - xhd
  end
  per(st.phy, n)[j] = st.rley[j]
  per(st.phz, n)[j] = st.rlez[j]
  return gainda, xled, xted
end

-- The vortices of strip j (MAKESURF's innermost loop).
local function strip_vortices(g, s, j, ctx, ctl)
  local st, v = g.strip, g.vor
  local secl, secr = ctx.secl, ctx.secr
  local fc = ctx.fc
  local chordc = st.chord[j]
  local clafc = (1. - fc) * (ctx.chordl / chordc) * secl.claf + fc * (ctx.chordr / chordc) * secr.claf
  local xpt, xvr, _, xcp = cspacer(s.nvc, s.cspace, clafc)
  st.ijfrst[j] = g.nvor + 1
  st.nvstrp[j] = s.nvc
  local akima = avlfile.akima
  for ivc = 1, s.nvc do
    g.nvor = g.nvor + 1
    local i = g.nvor
    v.rv1x[i] = st.rle1x[j] + xvr[ivc] * st.chord1[j]
    v.rv1y[i], v.rv1z[i] = st.rle1y[j], st.rle1z[j]
    v.rv2x[i] = st.rle2x[j] + xvr[ivc] * st.chord2[j]
    v.rv2y[i], v.rv2z[i] = st.rle2y[j], st.rle2z[j]
    v.rvx[i] = st.rlex[j] + xvr[ivc] * chordc
    v.rvy[i], v.rvz[i] = st.rley[j], st.rlez[j]
    v.rcx[i] = st.rlex[j] + xcp[ivc] * chordc
    v.rcy[i], v.rcz[i] = st.rley[j], st.rlez[j]
    -- sasec holds camber slopes: interpolate their values
    local slopel = akima(secl.xasec, secl.sasec, secl.nasec, xcp[ivc])
    local sloper = akima(secr.xasec, secr.sasec, secr.nasec, xcp[ivc])
    v.slopec[i] = (1. - fc) * (ctx.chordl / chordc) * slopel + fc * (ctx.chordr / chordc) * sloper
    slopel = akima(secl.xasec, secl.sasec, secl.nasec, xvr[ivc])
    sloper = akima(secr.xasec, secr.sasec, secr.nasec, xvr[ivc])
    v.slopev[i] = (1. - fc) * (ctx.chordl / chordc) * slopel + fc * (ctx.chordr / chordc) * sloper
    local dxoc = xpt[ivc + 1] - xpt[ivc]
    v.dxv[i] = dxoc * chordc
    v.chordv[i] = chordc
    v.lvcomp[i] = s.lncomp
    v.lvalbe[i] = s.lfalbe
    for n = 1, g.ncontrol do
      local c = ctl[n]
      local d = 0.0
      if c then
        local fracle = (c.xled / chordc - xpt[ivc]) / dxoc
        local fracte = (c.xted / chordc - xpt[ivc]) / dxoc
        fracle = math.min(1.0, math.max(0.0, fracle))
        fracte = math.min(1.0, math.max(0.0, fracte))
        d = c.gainda * (fracte - fracle)
      end
      per(v.dcontrol, n)[i] = d
    end
    v.lvnc[i] = s.lfwake
  end
end

-- The strips between sections isec and isec+1.
local function interval(g, s, isec, ypt, ycp, iptloc)
  local st = g.strip
  local secs = s.sections
  local secl, secr = secs[isec], secs[isec + 1]
  local scal, tran = s.xyzscal, s.xyztran
  local lx = scal[1] * secl.xyzle[1] + tran[1]
  local ly = scal[2] * secl.xyzle[2] + tran[2]
  local lz = scal[3] * secl.xyzle[3] + tran[3]
  local rx = scal[1] * secr.xyzle[1] + tran[1]
  local ry = scal[2] * secr.xyzle[2] + tran[2]
  local rz = scal[3] * secr.xyzle[3] + tran[3]
  local width = sqrt((ry - ly) * (ry - ly) + (rz - lz) * (rz - lz))
  local chordl, chordr = scal[1] * secl.chord, scal[1] * secr.chord
  local aincl = secl.ainc + s.addinc
  local aincr = secr.ainc + s.addinc
  local chsinl, chsinr = chordl * sin(aincl), chordr * sin(aincr)
  local chcosl, chcosr = chordl * cos(aincl), chordr * cos(aincr)
  -- control declarations of each variable at the two sections
  local iscl, iscr = {}, {}
  for _, c in ipairs(secl.controls) do iscl[c.index] = c end
  for _, c in ipairs(secr.controls) do iscr[c.index] = c end
  -- design-variable sensitivities of the chord's sine and cosine projections
  local chsinl_g, chcosl_g, chsinr_g, chcosr_g = {}, {}, {}, {}
  for n = 1, g.ndesign do
    chsinl_g[n], chcosl_g[n], chsinr_g[n], chcosr_g[n] = 0.0, 0.0, 0.0, 0.0
    for _, d in ipairs(secl.designs) do
      if d.index == n then
        chsinl_g[n] = chcosl * d.gain * DTR
        chcosl_g[n] = -chsinl * d.gain * DTR
      end
    end
    for _, d in ipairs(secr.designs) do
      if d.index == n then
        chsinr_g[n] = chcosr * d.gain * DTR
        chcosr_g[n] = -chsinr * d.gain * DTR
      end
    end
  end
  local iptl, iptr = iptloc[isec], iptloc[isec + 1]
  local ctx = { secl = secl, secr = secr, chordl = chordl, chordr = chordr }
  for ispan = 1, iptr - iptl do
    local ipt1, ipt2 = iptl + ispan - 1, iptl + ispan
    local ivs = iptl + ispan - 1
    local span = ypt[iptr] - ypt[iptl]
    local f1 = (ypt[ipt1] - ypt[iptl]) / span
    local f2 = (ypt[ipt2] - ypt[iptl]) / span
    local fc = (ycp[ivs] - ypt[iptl]) / span
    g.nstrip = g.nstrip + 1
    s.nj = s.nj + 1
    local j = g.nstrip
    st.rle1x[j] = (1.0 - f1) * lx + f1 * rx
    st.rle1y[j] = (1.0 - f1) * ly + f1 * ry
    st.rle1z[j] = (1.0 - f1) * lz + f1 * rz
    st.chord1[j] = (1.0 - f1) * chordl + f1 * chordr
    st.rle2x[j] = (1.0 - f2) * lx + f2 * rx
    st.rle2y[j] = (1.0 - f2) * ly + f2 * ry
    st.rle2z[j] = (1.0 - f2) * lz + f2 * rz
    st.chord2[j] = (1.0 - f2) * chordl + f2 * chordr
    st.rlex[j] = (1.0 - fc) * lx + fc * rx
    st.rley[j] = (1.0 - fc) * ly + fc * ry
    st.rlez[j] = (1.0 - fc) * lz + fc * rz
    st.chord[j] = (1.0 - fc) * chordl + fc * chordr
    st.wstrip[j] = abs(f2 - f1) * width
    st.tanle[j] = (rx - lx) / width
    st.tante[j] = (rx + chordr - lx - chordl) / width
    local chsin = chsinl + fc * (chsinr - chsinl)
    local chcos = chcosl + fc * (chcosr - chcosl)
    st.ainc[j] = math.atan(chsin, chcos)
    local ag = {}
    for n = 1, g.ndesign do
      local chsin_g = (1.0 - fc) * chsinl_g[n] + fc * chsinr_g[n]
      local chcos_g = (1.0 - fc) * chcosl_g[n] + fc * chcosr_g[n]
      ag[n] = (chcos * chsin_g - chsin * chcos_g) / (chsin * chsin + chcos * chcos)
    end
    st.ainc_g[j] = ag
    ctx.fc = fc
    local ctl = {}
    for n = 1, g.ncontrol do
      local cl, cr = iscl[n], iscr[n]
      if cl and cr then
        local gainda, xled, xted = strip_control(g, s, j, n, cl, cr, ctx)
        ctl[n] = { gainda = gainda, xled = xled, xted = xted }
      else
        per(st.vhx, n)[j], per(st.vhy, n)[j], per(st.vhz, n)[j] = 0.0, 0.0, 0.0
        per(st.vrefl, n)[j] = 0.0
        per(st.phx, n)[j], per(st.phy, n)[j], per(st.phz, n)[j] = 0.0, 0.0, 0.0
      end
    end
    local clcd = {}
    for l = 1, 6 do clcd[l] = (1.0 - fc) * secl.clcd[l] + fc * secr.clcd[l] end
    st.clcd[j] = clcd
    st.lviscstrp[j] = clcd[4] ~= 0.0
    st.lssurf[j] = s.index
    st.isec[j], st.fsec[j] = isec, fc     -- where the strip is between sections (polars)
    strip_vortices(g, s, j, ctx, ctl)
  end
end

-- Builds the strips and vortices of surface s (MAKESURF). Returns true, or nil and a message.
function M.makesurf(g, s)
  avlfile = avlfile or require("avlfile")
  arrays(g)
  local nsec = #s.sections
  if nsec < 2 then return nil, "*** Need at least 2 sections per surface." end
  if s.nvc > KCMAX then s.nvc = KCMAX end
  s.imags = 1
  s.ifrst = g.nvor + 1
  s.jfrst = g.nstrip + 1
  s.nk = s.nvc
  s.nj = 0
  local ypt, ycp, iptloc = spanwise(s, s.sections, nsec)
  if not ypt then return nil, ycp end
  for isec = 1, nsec - 1 do
    interval(g, s, isec, ypt, ycp, iptloc)
  end
  local sum, wtot = 0.0, 0.0
  local st = g.strip
  for jj = 1, s.nj do
    local j = s.jfrst + jj - 1
    sum = sum + st.wstrip[j] * st.chord[j]
    wtot = wtot + st.wstrip[j]
  end
  s.ssurf = sum
  s.cavesurf = wtot == 0.0 and 0.0 or sum / wtot
  return true
end

-- Adds the image of surface s reflected about y = ydupl (SDUPL).
function M.sdupl(g, s, ydupl, msg)
  local st, v = g.strip, g.vor
  g.nsurf = g.nsurf + 1
  local nni = g.nsurf
  local d = {
    index = nni, title = s.title .. " (" .. msg .. ")", lncomp = s.lncomp,
    lfwake = s.lfwake, lfalbe = s.lfalbe, lfload = s.lfload, lrange = s.lrange,
    ifrst = g.nvor + 1, jfrst = g.nstrip + 1, nj = s.nj, nk = s.nk,
    ssurf = s.ssurf, cavesurf = s.cavesurf, imags = -s.imags, image = true, source = s.index,
  }
  g.surf[nni] = d
  local yoff = 2.0 * ydupl
  local nvc = d.nk
  for ivs = 1, d.nj do
    g.nstrip = g.nstrip + 1
    local jji = d.jfrst + ivs - 1
    local jj = s.jfrst + ivs - 1
    st.rle1x[jji], st.rle1y[jji], st.rle1z[jji] = st.rle2x[jj], -st.rle2y[jj] + yoff, st.rle2z[jj]
    st.chord1[jji] = st.chord2[jj]
    st.rle2x[jji], st.rle2y[jji], st.rle2z[jji] = st.rle1x[jj], -st.rle1y[jj] + yoff, st.rle1z[jj]
    st.chord2[jji] = st.chord1[jj]
    st.rlex[jji], st.rley[jji], st.rlez[jji] = st.rlex[jj], -st.rley[jj] + yoff, st.rlez[jj]
    st.chord[jji] = st.chord[jj]
    st.wstrip[jji] = st.wstrip[jj]
    st.tanle[jji] = -st.tanle[jj]
    st.ainc[jji] = st.ainc[jj]
    st.lssurf[g.nstrip] = nni
    st.ainc_g[jji] = { table.unpack(st.ainc_g[jj]) }
    for n = 1, g.ncontrol do
      per(st.vrefl, n)[jji] = st.vrefl[n][jj]
      per(st.vhx, n)[jji] = st.vhx[n][jj]
      per(st.vhy, n)[jji] = -st.vhy[n][jj]
      per(st.vhz, n)[jji] = st.vhz[n][jj]
      per(st.phx, n)[jji] = st.phx[n][jj]
      per(st.phy, n)[jji] = -st.phy[n][jj] + yoff
      per(st.phz, n)[jji] = st.phz[n][jj]
    end
    st.ijfrst[jji] = g.nvor + 1
    st.nvstrp[jji] = nvc
    st.clcd[jji] = { table.unpack(st.clcd[jj]) }
    st.lviscstrp[jji] = st.lviscstrp[jj]
    st.isec[jji], st.fsec[jji] = st.isec[jj], st.fsec[jj]
    for ivc = 1, nvc do
      g.nvor = g.nvor + 1
      local iii = st.ijfrst[jji] + ivc - 1
      local ii = st.ijfrst[jj] + ivc - 1
      v.rv1x[iii], v.rv1y[iii], v.rv1z[iii] = v.rv2x[ii], -v.rv2y[ii] + yoff, v.rv2z[ii]
      v.rv2x[iii], v.rv2y[iii], v.rv2z[iii] = v.rv1x[ii], -v.rv1y[ii] + yoff, v.rv1z[ii]
      v.rvx[iii], v.rvy[iii], v.rvz[iii] = v.rvx[ii], -v.rvy[ii] + yoff, v.rvz[ii]
      v.rcx[iii], v.rcy[iii], v.rcz[iii] = v.rcx[ii], -v.rcy[ii] + yoff, v.rcz[ii]
      v.slopec[iii] = v.slopec[ii]
      v.slopev[iii] = v.slopev[ii]
      v.dxv[iii] = v.dxv[ii]
      v.chordv[iii] = v.chordv[ii]
      v.lvcomp[iii] = d.lncomp
      v.lvalbe[iii] = v.lvalbe[ii]
      v.lvnc[iii] = v.lvnc[ii]
      for n = 1, g.ncontrol do
        local rsgn = st.vrefl[n][jj]
        per(v.dcontrol, n)[iii] = -v.dcontrol[n][ii] * rsgn
      end
    end
  end
end

-- A normal vector perpendicular to the camber line at angle ang and to the bound leg eb, and
-- its design-variable derivatives (ENCALC's two identical blocks). enorm is the vector whose
-- components enter EMAG_G (AVL uses the control-point normal in both).
local function normal(ang, esy, esz, ebx, eby, ebz, ag, ndesign)
  local sinc, cosc = sin(ang), cos(ang)
  local ecx, ecy, ecz = cosc, -sinc * esy, -sinc * esz
  local x = ecy * ebz - ecz * eby
  local y = ecz * ebx - ecx * ebz
  local z = ecx * eby - ecy * ebx
  local emag = sqrt(x * x + y * y + z * z)
  if emag == 0.0 then return 0.0, esy, esz, nil end
  local nx, ny, nz = x / emag, y / emag, z / emag
  local gx, gy, gz = {}, {}, {}
  for n = 1, ndesign do
    local egx = -sinc * ag[n]
    local egy = -cosc * esy * ag[n]
    local egz = -cosc * esz * ag[n]
    gx[n] = egy * ebz - egz * eby
    gy[n] = egz * ebx - egx * ebz
    gz[n] = egx * eby - egy * ebx
  end
  return nx, ny, nz, { gx, gy, gz, emag }
end

-- Linearized rotation of normal (ex, ey, ez) about the hinge (hx, hy, hz) by angle ang_ddc
-- per unit deflection: the change EQ*ANG_DDC.
local function hinge_rate(ex, ey, ez, hx, hy, hz, ang_ddc)
  local endot = ex * hx + ey * hy + ez * hz
  local epx, epy, epz = ex - endot * hx, ey - endot * hy, ez - endot * hz
  local eqx = hy * epz - hz * epy
  local eqy = hz * epx - hx * epz
  local eqz = hx * epy - hy * epx
  return eqx * ang_ddc, eqy * ang_ddc, eqz * ang_ddc
end

-- Normals of strips, control points and bound vortices, and their derivatives with respect to
-- control deflections and design variables (ENCALC). deldes[n]: design variable values.
function M.encalc(g, deldes)
  arrays(g)
  local st, v = g.strip, g.vor
  local saxfr = g.saxfr
  local nc, nd = g.ncontrol, g.ndesign
  for n = 1, nc do
    per(v.enc_d, n)
    per(v.env_d, n)
  end
  for n = 1, nd do
    per(v.enc_g, n)
    per(v.env_g, n)
  end
  for j = 1, g.nstrip do
    local i = st.ijfrst[j]
    local dxle, dyle, dzle = v.rv2x[i] - v.rv1x[i], v.rv2y[i] - v.rv1y[i], v.rv2z[i] - v.rv1z[i]
    local axle, ayle, azle = v.rvx[i], v.rvy[i], v.rvz[i]
    i = st.ijfrst[j] + (st.nvstrp[j] - 1)
    local dxte, dyte, dzte = v.rv2x[i] - v.rv1x[i], v.rv2y[i] - v.rv1y[i], v.rv2z[i] - v.rv1z[i]
    local axte, ayte, azte = v.rvx[i], v.rvy[i], v.rvz[i]
    local dxt = (1.0 - saxfr) * dxle + saxfr * dxte
    local dyt = (1.0 - saxfr) * dyle + saxfr * dyte
    local dzt = (1.0 - saxfr) * dzle + saxfr * dzte
    local dmag = sqrt(dxt * dxt + dyt * dyt + dzt * dzt)
    st.essx[j], st.essy[j], st.essz[j] = dxt / dmag, dyt / dmag, dzt / dmag
    local dyz = sqrt(dyt * dyt + dzt * dzt)
    st.ensy[j] = -dzt / dyz
    st.ensz[j] = dyt / dyz
    st.xsref[j] = (1.0 - saxfr) * axle + saxfr * axte
    st.ysref[j] = (1.0 - saxfr) * ayle + saxfr * ayte
    st.zsref[j] = (1.0 - saxfr) * azle + saxfr * azte
    local esy, esz = st.ensy[j], st.ensz[j]
    st.lstripoff[j] = false
    local ag = {}
    for n = 1, nd do ag[n] = st.ainc_g[j][n] or 0.0 end
    for ii = 1, st.nvstrp[j] do
      i = st.ijfrst[j] + (ii - 1)
      local dxb, dyb, dzb = v.rv2x[i] - v.rv1x[i], v.rv2y[i] - v.rv1y[i], v.rv2z[i] - v.rv1z[i]
      local emag = sqrt(dxb * dxb + dyb * dyb + dzb * dzb)
      local ebx, eby, ebz = dxb / emag, dyb / emag, dzb / emag
      local ang = st.ainc[j] - atan(v.slopec[i])
      for n = 1, nd do ang = ang + ag[n] * deldes[n] end
      local x, y, z, gd = normal(ang, esy, esz, ebx, eby, ebz, ag, nd)
      v.encx[i], v.ency[i], v.encz[i] = x, y, z
      for n = 1, nd do
        local gx, gy, gz = 0.0, 0.0, 0.0
        if gd then
          local cx, cy, cz, cm = gd[1][n], gd[2][n], gd[3][n], gd[4]
          local emag_g = x * cx + y * cy + z * cz
          gx, gy, gz = (cx - x * emag_g) / cm, (cy - y * emag_g) / cm, (cz - z * emag_g) / cm
        end
        v.enc_g[n][i] = { gx, gy, gz }
      end
      ang = st.ainc[j] - atan(v.slopev[i])
      for n = 1, nd do ang = ang + ag[n] * deldes[n] end
      local vx, vy, vz, gv = normal(ang, esy, esz, ebx, eby, ebz, ag, nd)
      v.envx[i], v.envy[i], v.envz[i] = vx, vy, vz
      for n = 1, nd do
        local gx, gy, gz = 0.0, 0.0, 0.0
        if gv then
          -- AVL forms EMAG_G here with the control-point normal ENC
          local cx, cy, cz, cm = gv[1][n], gv[2][n], gv[3][n], gv[4]
          local emag_g = x * cx + y * cy + z * cz
          gx, gy, gz = (cx - vx * emag_g) / cm, (cy - vy * emag_g) / cm, (cz - vz * emag_g) / cm
        end
        v.env_g[n][i] = { gx, gy, gz }
      end
      for n = 1, nc do
        local cdx, cdy, cdz, vdx, vdy, vdz = 0.0, 0.0, 0.0, 0.0, 0.0, 0.0
        local dc = v.dcontrol[n] and v.dcontrol[n][i] or 0.0
        if dc ~= 0.0 then
          local ang_ddc = DTR * dc
          local hx, hy, hz = st.vhx[n][j], st.vhy[n][j], st.vhz[n][j]
          cdx, cdy, cdz = hinge_rate(x, y, z, hx, hy, hz, ang_ddc)
          vdx, vdy, vdz = hinge_rate(vx, vy, vz, hx, hy, hz, ang_ddc)
          cdx, cdy, cdz = 0.0 + cdx, 0.0 + cdy, 0.0 + cdz
          vdx, vdy, vdz = 0.0 + vdx, 0.0 + vdy, 0.0 + vdz
        end
        v.enc_d[n][i] = { cdx, cdy, cdz }
        v.env_d[n][i] = { vdx, vdy, vdz }
      end
    end
  end
end

return M
