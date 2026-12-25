-- output.lua: results as text, in AVL's layouts. From AVL 3.52 (Mark Drela and Harold
-- Youngren, GPL-2.0-or-later): aoutmrf.f (MRFTOT, MRFSTRP, MRFHINGE, MRFBODY; machine-readable, full
-- precision) and aoutput.f (OUTTOT, OUTHINGE, OUTBODY, DERMATS).

local M = {}

local PI = 4.0 * math.atan(1.0)
local DTR = PI / 180.0
local SATYPE = "Standard axis orientation,  X fwd, Z down"

local function es(x) return ("%23.15E"):format(x) end

local function row(vals, label, gap)
  local t = {}
  for i, v in ipairs(vals) do t[i] = es(v) end
  return table.concat(t) .. (" "):rep(gap or 6) .. label
end

local function pad(s, n) return (s .. (" "):rep(n)):sub(1, n) end

-- Fortran's Gw.d: d significant digits, with an exponent (0.ddddE+xx) outside 0.1 to 10^d.
local function fg(x, w, d)
  if x == 0 then return ("%" .. w - 4 .. "." .. d - 1 .. "f    "):format(x) end
  local m, e = ("%." .. d - 1 .. "e"):format(math.abs(x)):match("^(.*)e(.*)$")
  e = tonumber(e) + 1                                   -- x = 0.m * 10^e
  if e >= 0 and e <= d then
    return ("%" .. w - 4 .. "." .. d - e .. "f    "):format(x)
  end
  local s = (x < 0 and "-" or "") .. "0." .. m:gsub("%.", "") .. ("E%+03d"):format(e)
  return (" "):rep(w - #s) .. s
end
M.fg = fg

-- Body-axis and stability-axis rates, and the stability-axis moments (OUTTOT's first part).
local function axes(g, s, r)
  local ca, sa = math.cos(s.alfa), math.sin(s.alfa)
  local w = s.wrot
  local o = {}
  o.rx_s = (w[1] * ca + w[3] * sa) * g.bref / 2.0
  o.rz_s = (w[3] * ca - w[1] * sa) * g.bref / 2.0
  o.rx_b = w[1] * g.bref / 2.0
  o.ry_b = w[2] * g.cref / 2.0
  o.rz_b = w[3] * g.bref / 2.0
  o.crsax = r.cmtot[1] * ca + r.cmtot[3] * sa
  o.cnsax = r.cmtot[3] * ca - r.cmtot[1] * sa
  return o
end

-- MRFTOT: total forces, full precision.
function M.mrftot(g, s, r, rc, fileid)
  local dir = -1.0
  local o = axes(g, s, r)
  local L = { fileid, "VERSION 1.0", "Vortex Lattice Output -- Total Forces", pad(g.title, 60),
    ("%6d      | # surfaces"):format(g.nsurf), ("%6d      | # strips"):format(g.nstrip),
    ("%6d      | # vortices"):format(g.nvor) }
  if g.iysym > 0 then L[#L + 1] = row({ g.ysym }, "| Y Symmetry: Wall plane") end
  if g.iysym < 0 then L[#L + 1] = row({ g.ysym }, "| Y Symmetry: Free surface") end
  if g.izsym > 0 then L[#L + 1] = row({ g.zsym }, "| Z Symmetry: Ground plane") end
  if g.izsym < 0 then L[#L + 1] = row({ g.zsym }, "| Z Symmetry: Free surface") end
  L[#L + 1] = row({ g.sref, g.cref, g.bref }, "| Sref, Cref, Bref")
  L[#L + 1] = row(s.xyzref, "| Xref, Yref, Zref")
  L[#L + 1] = SATYPE
  L[#L + 1] = rc.title
  L[#L + 1] = row({ s.alfa / DTR, dir * o.rx_b, dir * o.rx_s }, "| Alpha, pb/2V, p'b/2V")
  L[#L + 1] = row({ s.beta / DTR, o.ry_b }, "| Beta, qc/2V")
  L[#L + 1] = row({ g.amach, dir * o.rz_b, dir * o.rz_s }, "| Mach, rb/2V, r'b/2V")
  L[#L + 1] = row({ dir * r.cftot[1], dir * r.cmtot[1], dir * o.crsax }, "| CXtot, Cltot, Cl'tot")
  L[#L + 1] = row({ r.cftot[2], r.cmtot[2] }, "| CYtot, Cmtot")
  L[#L + 1] = row({ dir * r.cftot[3], dir * r.cmtot[3], dir * o.cnsax }, "| CZtot, Cntot, Cn'tot")
  L[#L + 1] = row({ r.cltot }, "| CLtot")
  L[#L + 1] = row({ r.cdtot }, "| CDtot")
  L[#L + 1] = row({ r.cdvtot, r.cdtot - r.cdvtot }, "| CDvis, CDind")
  L[#L + 1] = row({ r.clff, r.cdff, r.cyff, r.spanef }, "| Trefftz Plane: CLff, CDff, CYff, e")
  L[#L + 1] = "CONTROL"
  L[#L + 1] = ("%6d"):format(g.ncontrol)
  for k = 1, g.ncontrol do L[#L + 1] = es(s.delcon[k]) .. "  " .. pad(g.dname[k], 16) end
  L[#L + 1] = "DESIGN"
  L[#L + 1] = ("%6d"):format(g.ndesign)
  for k = 1, g.ndesign do L[#L + 1] = es(s.deldes[k]) .. "  " .. pad(g.gname[k], 16) end
  return table.concat(L, "\n") .. "\n"
end

-- MRFSTRP: surface and strip forces, full precision.
function M.mrfstrp(g, s, r)
  local dir = -1.0
  local st = g.strip
  local L = { "STRP", "VERSION 1.0", SATYPE, row({ g.sref, g.cref, g.bref }, "| Sref, Cref, Bref"),
    row(s.xyzref, "| Xref, Yref, Zref"),
    "Surface and Strip Forces by surface (referred to Sref,Cref,Bref about Xref,Yref,Zref)",
    ("%6d      | surfaces"):format(g.nsurf) }
  for n, sf in ipairs(g.surf) do
    local su = r.surf[n]
    L[#L + 1] = "SURFACE"
    L[#L + 1] = pad(sf.title, 40)
    L[#L + 1] = ("%4d %4d %4d %4d    | Surface #, # Chordwise, # Spanwise, First strip"):format(
      n, sf.nk, sf.nj, sf.jfrst)
    L[#L + 1] = row({ sf.ssurf, sf.cavesurf }, "| Surface area Ssurf, Ave. chord Cave", 3)
    L[#L + 1] = row({ su.cl, dir * su.cm[1], su.cy, su.cm[2], su.cd, dir * su.cm[3], su.cd - su.cdv,
      su.cdv }, "| CLsurf, Clsurf, CYsurf, Cmsurf, CDsurf, Cnsurf, CDisurf, CDvsurf; Forces "
      .. "referred to Sref, Cref, Bref about Xref, Yref, Zref", 3)
    L[#L + 1] = row({ su.cl_l, su.cd_l }, "| CL_srf CD_srf; Forces referred to Ssurf, Cave", 3)
    L[#L + 1] = "Strip Forces referred to Strip Area, Chord"
    L[#L + 1] = "j, Xle, Yle, Zle, Chord, Area, c_cl, ai, cl_perp, cl, cd, cdv, cm_c/4, cm_LE, C.P.x/c"
    for j = sf.jfrst, sf.jfrst + sf.nj - 1 do
      local xcp = 999.
      if r.cl_lstrp[j] ~= 0. then xcp = 0.25 - r.cmc4_lstrp[j] / r.cl_lstrp[j] end
      local t = { st.rlex[j], st.rley[j], st.rlez[j], st.chord[j], st.wstrip[j] * st.chord[j],
        r.cnc[j], r.dwwake[j], r.clt_lstrp[j], r.cl_lstrp[j], r.cd_lstrp[j], r.cdv_lstrp[j],
        r.cmc4_lstrp[j], r.cmle_lstrp[j], xcp }
      for k = 1, #t do t[k] = es(t[k]) end
      L[#L + 1] = ("%4d"):format(j) .. table.concat(t)
    end
  end
  return table.concat(L, "\n") .. "\n"
end

-- MRFHINGE: control hinge moments, full precision.
function M.mrfhinge(g, r)
  local L = { "HINGE", "VERSION 1.0", SATYPE, row({ g.sref, g.cref }, "| Sref, Cref"),
    ("%4d  | # controls"):format(g.ncontrol) }
  for n = 1, g.ncontrol do
    L[#L + 1] = es(r.chinge[n]) .. "  " .. pad(g.dname[n], 16)
      .. "  | Control Hinge Moments (referred to Sref, Cref) : Chinge, Control"
  end
  return table.concat(L, "\n") .. "\n"
end

-- OUTHINGE: control hinge moments as AVL prints them on the screen.
function M.outhinge(g, s, r)
  local line = " ---------------------------------------------------------------"
  local L = { line, " Control Hinge Moments",
    (" (referred to    Sref =%s   Cref =%10.4f)"):format(fg(g.sref, 12, 4), g.cref), "",
    " Control          Chinge      Deflection", " ---------------- ----------- -----------" }
  for n = 1, g.ncontrol do
    L[#L + 1] = (" %s%s   %s"):format(pad(g.dname[n], 16), fg(r.chinge[n], 12, 4),
      fg(s.delcon[n], 12, 4))
  end
  L[#L + 1] = line
  return table.concat(L, "\n") .. "\n"
end

-- The coefficients of body ib, in the order AVL prints them.
local function body_row(g, r, ib)
  local b, f = g.body[ib], r.body[ib]
  return b, { b.length, b.area, b.volume, f.cl, f.cd, f.cm[2], f.cf[2], -f.cm[3], -f.cm[1] }
end

-- MRFBODY: body forces, full precision. (AVL prints blanks for the titles, by a wrong index.)
function M.mrfbody(g, s, r)
  local L = { "BODY", "VERSION 1.0", SATYPE, row({ g.sref, g.cref, g.bref }, "| Sref, Cref, Bref"),
    row(s.xyzref, "| Xref, Yref, Zref"), ("%4d | # bodies"):format(g.nbody) }
  for ib = 1, g.nbody do
    local b, v = body_row(g, r, ib)
    L[#L + 1] = "BODY"
    L[#L + 1] = b.title
    L[#L + 1] = ("%4d "):format(ib) .. row(v, "| Body Forces (referred to Sref,Cref,Bref "
      .. "about Xref,Yref,Zref) : Ibdy Length Asurf Vol CL CD Cm CY Cn Cl", 1)
  end
  return table.concat(L, "\n") .. "\n"
end

-- OUTBODY: body forces as AVL prints them on the screen (its heading's flight condition left out).
function M.outbody(g, r)
  local line = " ---------------------------------------------------------------"
  local L = { line, " Body Forces (referred to Sref,Cref,Bref about Xref,Yref,Zref)", "",
    " Ibdy       Length        Asurf          Vol          CL          CD          Cm"
      .. "          CY          Cn          Cl" }
  for ib = 1, g.nbody do
    local b, v = body_row(g, r, ib)
    L[#L + 1] = (" %4d %12.6f %12.6f %12.6f%12.6f%12.6f%12.6f%12.6f%12.6f%12.6f   %s"):format(ib,
      v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9], b.title)
  end
  L[#L + 1] = line
  return table.concat(L, "\n") .. "\n"
end

-- DERMATS in machine-readable form (after MRFTOT, as AVL writes it).
function M.mrfst(g, s, r, rc, d)
  local L = { M.mrftot(g, s, r, rc, "DERMATS"):sub(1, -2), "", "Stability-axis derivatives...",
    "alpha, beta" }
  local function two(a, label) L[#L + 1] = es(d[a .. "a"]) .. es(d[a .. "b"]) .. "  " .. label end
  two("CL", "| z' force CL  : CLa, CLb")
  two("CY", "| y force CY   : CYa, CYb")
  two("CD", "| x' force CD  : CDa, CDb")
  two("Cl", "| x' mom.  Cl' : Cla, Clb")
  two("Cm", "| y  mom.  Cm  : Cma, Cmb")
  two("Cn", "| z' mom.  Cn' : Cna, Cnb")
  L[#L + 1] = "roll rate  p', pitch rate  q', yaw rate  r'"
  local function three(a, label)
    L[#L + 1] = es(d[a .. "p"]) .. es(d[a .. "q"]) .. es(d[a .. "r"]) .. "  " .. label
  end
  three("CL", "| z' force CL  : CLp, CLq, CLr")
  three("CY", "| y force CY   : CYp, CYq, CYr")
  three("CD", "| x' force CD  : CDp, CDq, CDr")
  three("Cl", "| x' mom.  Cl' : Clp, Clq, Clr")
  three("Cm", "| y  mom.  Cm  : Cmp, Cmq, Cmr")
  three("Cn", "| z' mom.  Cn' : Cnp, Cnq, Cnr")
  local function vars(n, names, ch, labels)
    L[#L + 1] = ("%4d  %s"):format(n, labels[1])
    if n == 0 then return end
    for k = 1, n do L[#L + 1] = pad(names[k], 16) end
    local keys = { "CL", "CY", "CD", "Cl", "Cm", "Cn", "CDff", "e" }
    for i, key in ipairs(keys) do
      local t = {}
      for k = 1, n do t[k] = es(d[("%s%s%02d"):format(key, ch, k)]) end
      L[#L + 1] = table.concat(t) .. "  " .. labels[i + 1]
    end
  end
  vars(g.ncontrol, g.dname, "d", { "| # control vars", "| z' force CL  : CLd*",
    "| y force CY   : CYd*", "| x force CD   : CDd*", "| x' mom.  Cl' : Cld*",
    "| y mom.  Cm   : Cmd*", "| z' mom.  Cn  : Cnd*", "| Trefftz drag : CDffd*",
    "| span eff.    : ed*" })
  vars(g.ndesign, g.gname, "g", { "| # design vars", "| z' force CL  : CLg*",
    "| y force CY   : CYg*", "| x force CD   : CDg*", "| x' mom.  Cl' : Clg*",
    "| y mom.  Cm   : Cmg*", "| z' mom.  Cn  : Cng*", "| Trefftz drag : CDffg*",
    "| span eff.    : eg*" })
  L[#L + 1] = es(d.Xnp or -1.0E30) .. "  | Neutral point  Xnp"
  L[#L + 1] = es(d.spiral or -1.0E30) .. "  | Clb Cnr / Clr Cnb ( > 1 if spirally stable )"
  return table.concat(L, "\n") .. "\n"
end

-- OUTTOT: the total forces as AVL prints them on the screen.
function M.outtot(g, s, r, rc)
  local dir = -1.0
  local o = axes(g, s, r)
  local f = string.format
  local L = {
    " ---------------------------------------------------------------",
    " Vortex Lattice Output -- Total Forces", "",
    " Configuration: " .. g.title:sub(1, 60),
    f("     # Surfaces =%4d", g.nsurf), f("     # Strips   =%4d", g.nstrip),
    f("     # Vortices =%4d", g.nvor), "",
    f("  Sref =%12.5G   Cref =%12.5G   Bref =%12.5G", g.sref, g.cref, g.bref),
    f("  Xref =%12.5G   Yref =%12.5G   Zref =%12.5G", s.xyzref[1], s.xyzref[2], s.xyzref[3]),
    "", " " .. SATYPE, "", " Run case: " .. rc.title, "",
    f("  Alpha =%10.5f     pb/2V =%10.5f     p'b/2V =%10.5f", s.alfa / DTR, dir * o.rx_b, dir * o.rx_s),
    f("  Beta  =%10.5f     qc/2V =%10.5f", s.beta / DTR, o.ry_b),
    f("  Mach  =%10.3f     rb/2V =%10.5f     r'b/2V =%10.5f", g.amach, dir * o.rz_b, dir * o.rz_s),
    "",
    f("  CXtot =%10.5f     Cltot =%10.5f     Cl'tot =%10.5f", dir * r.cftot[1], dir * r.cmtot[1], dir * o.crsax),
    f("  CYtot =%10.5f     Cmtot =%10.5f", r.cftot[2], r.cmtot[2]),
    f("  CZtot =%10.5f     Cntot =%10.5f     Cn'tot =%10.5f", dir * r.cftot[3], dir * r.cmtot[3], dir * o.cnsax),
    "",
    f("  CLtot =%10.5f", r.cltot),
    f("  CDtot =%10.5f", r.cdtot),
    f("  CDvis =%10.5f     CDind =%10.7f", r.cdvtot, r.cdtot - r.cdvtot),
    f("  CLff  =%10.5f     CDff  =%10.7f    | Trefftz", r.clff, r.cdff),
    f("  CYff  =%10.5f         e =%10.4f    | Plane  ", r.cyff, r.spanef),
    "",
  }
  for k = 1, g.ncontrol do L[#L + 1] = f("   %s=%10.5f", pad(g.dname[k], 16), s.delcon[k]) end
  L[#L + 1] = " ---------------------------------------------------------------"
  return table.concat(L, "\n") .. "\n"
end

-- Surface and strip forces for the screen (after AVL's STRP output, fewer columns).
function M.outstrp(g, s, r)
  local f = string.format
  local st = g.strip
  local L = {}
  for n, sf in ipairs(g.surf) do
    local su = r.surf[n]
    L[#L + 1] = f(" Surface %d  %s: %d chordwise, %d spanwise, area %.5g, ave. chord %.5g", n,
      sf.title, sf.nk, sf.nj, sf.ssurf, sf.cavesurf)
    L[#L + 1] = f("   CL %9.5f  CD %9.5f  CDv %9.5f  CY %9.5f  Cm %9.5f (to Sref, Cref)",
      su.cl, su.cd, su.cdv, su.cy, su.cm[2])
    L[#L + 1] = "     j     Yle    Chord   c cl/cref      ai      cl      cd     cdv  cm_c/4"
    for j = sf.jfrst, sf.jfrst + sf.nj - 1 do
      L[#L + 1] = f("  %4d %7.4f %8.4f %8.4f %8.4f %7.4f %7.4f %7.4f %7.4f", j, st.rley[j],
        st.chord[j], r.cnc[j] / g.cref, r.dwwake[j], r.cl_lstrp[j], r.cd_lstrp[j],
        r.cdv_lstrp[j], r.cmc4_lstrp[j])
    end
  end
  return table.concat(L, "\n") .. "\n"
end

-- DERMATS as AVL prints it on the screen.
function M.outst(g, s, r, rc, d)
  local f = string.format
  local L = { M.outtot(g, s, r, rc), "", " Stability-axis derivatives...", "",
    "                             alpha                beta",
    "                  ----------------    ----------------" }
  local function two(lab, a)
    L[#L + 1] = f(" %s|    %sa =%11.6f    %sb =%11.6f", lab, a, d[a .. "a"], a, d[a .. "b"])
  end
  two("z' force CL ", "CL")
  two("y  force CY ", "CY")
  two("x  force CD ", "CD")
  two("x' mom.  Cl'", "Cl")
  two("y  mom.  Cm ", "Cm")
  two("z' mom.  Cn'", "Cn")
  L[#L + 1] = ""
  L[#L + 1] = "                     roll rate  p'     pitch rate  q'       yaw rate  r'"
  L[#L + 1] = "                  ----------------    ----------------    ----------------"
  local function three(lab, a)
    L[#L + 1] = f(" %s|    %sp =%11.6f    %sq =%11.6f    %sr =%11.6f", lab, a, d[a .. "p"], a,
      d[a .. "q"], a, d[a .. "r"])
  end
  three("z' force CL ", "CL")
  three("y  force CY ", "CY")
  three("x  force CD ", "CD")
  three("x' mom.  Cl'", "Cl")
  three("y  mom.  Cm ", "Cm")
  three("z' mom.  Cn'", "Cn")
  if g.ncontrol > 0 then
    local h = { "              " }
    for k = 1, g.ncontrol do h[#h + 1] = f("    %s d%02d ", pad(g.dname[k], 12), k) end
    L[#L + 1] = ""
    L[#L + 1] = table.concat(h)
    local rows = { { "z' force CL |", "  CLd" }, { "y  force CY |", "  CYd" },
      { "x  force CD |", "  CDd" }, { "x' mom.  Cl'|", "  Cld" }, { "y  mom.  Cm |", "  Cmd" },
      { "z' mom.  Cn'|", "  Cnd" }, { "Trefftz drag|", "CDffd" }, { "span eff.   |", "   ed" } }
    for _, rr in ipairs(rows) do
      local t = { " " .. rr[1] }
      local key = rr[2]:gsub("^%s+", "")
      for k = 1, g.ncontrol do
        t[#t + 1] = f(" %s%02d =%11.6f", rr[2], k, d[("%s%02d"):format(key, k)])
      end
      L[#L + 1] = table.concat(t)
    end
  end
  if d.Xnp then L[#L + 1] = "" L[#L + 1] = f(" Neutral point  Xnp =%11.6f", d.Xnp) end
  if d.spiral then
    L[#L + 1] = ""
    L[#L + 1] = f(" Clb Cnr / Clr Cnb  =%11.6f    (  > 1 if spirally stable )", d.spiral)
  end
  return table.concat(L, "\n") .. "\n"
end

return M
