-- The commands. `ask(prompt)` returns a line or nil at the end of input, `say(text)` prints a line:
-- the board passes sos.input and print, the tests pass a script of lines. Commands follow
-- XFOIL's names, with its top level and OPER menu on one prompt.
local naca = require("naca")
local panel = require("panel")
local inviscid = require("inviscid")
local viscous = require("viscous")
local files = require("fs")
local refine = require("refine")
-- The shared airfoil database (airfoils/airfoil.lua), if installed.
local has_db, airfoil = pcall(require, "airfoil")
if not has_db then airfoil = nil end

local HELP = [=[
naca <digits>        a NACA 4- or 5-digit section, paneled
load <file|name>     airfoil coordinates from a file, else from the airfoil database; paneled
                     (160 nodes, 240 if a corner is still over 40 degrees)
pane [<n>]           repanel the airfoil by curvature, with n nodes (160)
cadd [<deg> [<x1> <x2>]]  add points at the given coordinates' corners over deg (half the
                     largest), between x1 and x2, as XFOIL's GDES CADD; then repanel
save <file>          write the current airfoil's coordinates
show                 the airfoil and the flow settings
mach <M>             freestream Mach number (0)
xycm <x> <y>         moment reference point (0.25 0)
visc [<Re>]          viscous on (at Reynolds number Re) or off
re <Re>              Reynolds number
ncrit <N>            e^N transition criterion (9)
xtr <top> <bot>      forced transition x/c on each side (1 1: free transition)
iter <n>             Newton iterations per point (20; sequences get 5 more)
init                 start the boundary layers afresh at the next point
alfa <deg>           solve at an angle of attack
cl <CL>              solve for a lift coefficient
aseq <a1> <a2> <da>  a sequence of angles
cseq <c1> <c2> <dc>  a sequence of lift coefficients
pacc [<file>]        add each point to a polar file; without a file, stop
cpwr [<file>]        write x and Cp of the last point (to the screen without a file)
dump [<file>]        write the boundary layer of the last viscous point
help   quit]=]

local DEG = math.pi / 180

return function(ask, say, args)
  local buffer, foil, st              -- the airfoil as given, as paneled, and its solution
  local params = {}
  for k, v in pairs(panel.defaults) do params[k] = v end
  local mach, xref, yref = 0.0, 0.25, 0.0
  local visc, re, ncrit, xtr_top, xtr_bot, itmax = false, nil, 9.0, 1.0, 1.0, 20
  local vchanged = true               -- the viscous settings changed since the last point
  local polar                         -- the polar file points are added to
  local solved = false

  local function need(ok, err)
    if not ok then error({err}, 0) end
    return ok
  end
  local function num(w, what)
    return need(w and tonumber(w), what)
  end

  local function current(f, how)
    foil, st, solved = f, nil, false
    local amax, imax = panel.cang(f.x, f.y, f.n)
    say(("%s: %d nodes, %s, chord %.5f, %s trailing edge%s"):format(
        f.name, f.n, how, f.chord, f.sharp and "sharp" or "blunt",
        f.sharp and "" or (", gap %.5f"):format(f.dste)))
    if math.abs(amax) > 40.0 then
      say(("warning: a panel corner of %.1f degrees at node %d: more nodes ('pane <n>') or points ('cadd') may help"):format(amax, imax))
    end
  end

  local function solution()
    need(foil, "no airfoil: 'naca <digits>' or 'load <file>'")
    if not st then
      st = inviscid.new(foil, {mach = mach, xref = xref, yref = yref})
      say(("setting up the panel solution (%d nodes) ..."):format(foil.n))
      local t0 = files.clock()
      need(inviscid.ggcalc(st))
      say(("done in %.1f s"):format(files.clock() - t0))
    end
    st.minf, st.xref, st.yref = mach, xref, yref
    if visc and (vchanged or not st.v) then
      viscous.setup(st, {re = re, acrit = ncrit, xtr_top = xtr_top, xtr_bot = xtr_bot})
      st.v.warn = function(m) say("  " .. m) end
      st.v.note = function(m) say("  " .. m) end
      st.v.clock = files.clock
      vchanged = false
    end
    return st
  end

  -- Panels the buffer airfoil with the paneling parameters; if a corner is still over XFOIL's 40
  -- degrees at fewer than 240 nodes, panels it again at 240 for this airfoil.
  local function autopane(how)
    local f, warn = panel.pangen(buffer, params)
    if math.abs((panel.cang(f.x, f.y, f.n))) > 40.0 and params.npan < 240 then
      local p = {}
      for k, v in pairs(params) do p[k] = v end
      p.npan = 240
      f, warn = panel.pangen(buffer, p)
      how = how .. " (a corner over 40 degrees at " .. params.npan .. ")"
    end
    current(f, how)
    if warn then say("warning: " .. warn) end
  end

  -- polars can't mix flow conditions: XFOIL refuses these changes while one is open
  local function settable(what)
    need(not polar, "close the polar first ('pacc') to change " .. what)
  end

  local function polar_header(path)
    local lines = {
      "",
      "       foil (from XFOIL 6.99), " .. (visc and "viscous" or "inviscid"),
      "",
      " Calculated polar for: " .. foil.name,
      "",
      " 1 1 Reynolds number fixed          Mach number fixed",
      "",
      (" xtrf = %7.3f (top)    %9.3f (bottom)"):format(xtr_top, xtr_bot),
      (" Mach = %7.3f     Re = %9.3f e 6     Ncrit = %7.3f%7.3f"):format(
        mach, visc and re / 1e6 or 0, ncrit, ncrit),
      "",
      "   alpha    CL        CD       CDp       CM     Top_Xtr  Bot_Xtr  Top_Itr  Bot_Itr",
      "  ------ -------- --------- --------- -------- -------- -------- -------- --------",
    }
    need(files.write(path, table.concat(lines, "\n") .. "\n"))
  end

  local function report(converged)
    solved = true
    if not visc then
      say(("a = %7.3f   CL = %7.4f   Cm = %8.4f   CDp = %9.5f"):format(
          st.alfa / DEG, st.cl, st.cm, st.cdp))
    else
      local v = st.v
      say(("a = %7.3f   CL = %7.4f   Cm = %8.4f   CD = %9.5f   CDf = %9.5f   CDp = %9.5f"):format(
          st.alfa / DEG, st.cl, st.cm, st.cd, st.cdf, st.cd - st.cdf))
      say(("transition x/c: top %.4f, bottom %.4f"):format(v.xoctr[1], v.xoctr[2]))
      if not converged then say("warning: not converged: the point is left out of the polar") end
    end
    if not st.cp_ok then say("warning: local speed too large: the compressibility correction fails") end
    if polar and (converged or not visc) then
      local xt1, xt2, it1, it2 = 0.0, 0.0, 0.0, 0.0
      if visc then xt1, xt2, it1, it2 = st.v.xoctr[1], st.v.xoctr[2], st.v.tindex[1], st.v.tindex[2] end
      need(files.append(polar, ("%8.3f%9.4f%10.5f%10.5f%9.4f%9.4f%9.4f%9.4f%9.4f\n"):format(
           st.alfa / DEG, st.cl, visc and st.cd or 0.0, st.cdp, st.cm, xt1, xt2, it1, it2)))
    end
  end

  -- each Newton iteration: the residual, the biggest change and where (variable, station,
  -- side), the relaxation; its time (building the system, solving it, the update), memory in
  -- use; then the point as it stands
  local function progress(iter, rms, rmx, var, ibl, is, rlx, tb, ts, tu)
    say(("  %2d  rms %.3e  max %10.3e  %s at %d,%d%s"):format(
        iter, rms, rmx, var, ibl, is, rlx < 1.0 and ("  rlx %.3f"):format(rlx) or ""))
    say(("      %.1f s: build %.1f, solve %.1f, update %.1f; %.0f KB in use"):format(
        tb + ts + tu, tb, ts, tu, collectgarbage("count")))
    say(("      a = %.3f  CL = %.4f  Cm = %.4f  CD = %.5f  CDf = %.5f  transition %.4f, %.4f"):format(
        st.alfa / DEG, st.cl, st.cm, st.cd, st.cdf, st.v.xoctr[1], st.v.xoctr[2]))
  end

  -- one point; returns whether it converged (an inviscid point always does)
  local function point(spec, value, iters)
    local s = solution()
    if not visc then
      if spec == "alfa" then
        need(inviscid.specal(s, value * DEG))
        report(true)
      else
        local ok, why = inviscid.speccl(s, value)
        report(true)
        if not ok then say("warning: " .. why) end
      end
      return true
    end
    local t0 = files.clock()
    local ok, why
    if spec == "alfa" then
      ok, why = viscous.alfa(s, value * DEG, iters, progress)
    else
      ok, why = viscous.cl(s, value, iters, progress)
    end
    if ok == nil then need(nil, why) end
    say(("(%.1f s)"):format(files.clock() - t0))
    report(ok)
    return ok
  end

  local function alfa(deg) point("alfa", deg, itmax) end
  local function cl(value) point("cl", value, itmax) end

  -- a sequence of points; like XFOIL it stops after 4 unconverged points in a row
  local function sequence(w, spec)
    local a1, a2, da = num(w[2], "three numbers: first, last, step"), num(w[3], "three numbers"),
                       num(w[4], "three numbers")
    need(da ~= 0 and (a2 - a1) / da >= 0, "the step must go from the first value to the last")
    local count = math.floor((a2 - a1) / da + 0.5)
    local failed = 0
    for k = 0, count do
      if point(spec, a1 + k * da, itmax + 5) then
        failed = 0
      else
        failed = failed + 1
        if failed >= 4 then
          say("sequence stopped: 4 points in a row did not converge")
          break
        end
      end
    end
  end

  local function save_coords(path)
    local out = {foil.name}
    for i = 1, foil.n do out[#out + 1] = ("%12.7f %12.7f"):format(foil.x[i], foil.y[i]) end
    need(files.write(path, table.concat(out, "\n") .. "\n"))
    say(("wrote %d points to %s"):format(foil.n, path))
  end

  local function write_out(path, out, what)
    if path then
      need(files.write(path, table.concat(out, "\n") .. "\n"))
      say(("wrote %s to %s"):format(what, path))
    else
      for _, line in ipairs(out) do say(line) end
    end
  end

  -- Cp from the surface speed (the viscous one after a viscous point), as XFOIL's CPWR
  local function cpwr(path)
    need(solved, "no solution yet: 'alfa' or 'cl'")
    local minf, qinf = st.minf, st.qinf
    local beta = math.sqrt(1.0 - minf * minf)
    local bfac = 0.5 * minf * minf / (1.0 + beta)
    local out = {"#      x          Cp"}
    for i = 1, foil.n do
      local cpinc = 1.0 - (st.gam[i] / qinf) ^ 2
      out[#out + 1] = ("%12.5f%11.5f"):format(foil.x[i], cpinc / (beta + bfac * cpinc))
    end
    write_out(path, out, ("Cp at %d nodes"):format(foil.n))
  end

  -- the boundary layer along the surface and the wake, as XFOIL's DUMP
  local function dump(path)
    need(solved and visc and st.v and st.v.lblini, "no viscous solution yet: 'visc', then 'alfa'")
    local v, n = st.v, foil.n
    inviscid.comset(st)
    local qinf, tk = st.qinf, st.tklam
    local hstinv = 0.4 * (st.minf / qinf) ^ 2 / (1.0 + 0.2 * st.minf * st.minf)
    local hkin = require("blsys").hkin
    local out = {"#    s        x        y     Ue/Vinf    Dstar     Theta      Cf       H"
                 .. "       H*        P         m          K"}
    local function ue_of(q)
      local r = q / qinf
      return r * (1.0 - tk) / (1.0 - tk * r * r)
    end
    for i = 1, n do
      local is = st.gam[i] < 0.0 and 2 or 1
      local ibl = is == 1 and v.iblte[1] - i + 1 or v.iblte[2] + i - n
      local ds, th, ts = v.dstr[is][ibl], v.thet[is][ibl], v.tstr[is][ibl]
      local cf = v.tau[is][ibl] / (0.5 * qinf * qinf)
      local h, hs = 1.0, 1.0
      if th ~= 0.0 then h, hs = ds / th, ts / th end
      local ue = ue_of(st.gam[i])
      local amsq = ue * ue * hstinv / (0.4 * (1.0 - 0.5 * ue * ue * hstinv))
      local hk = hkin(h, amsq)
      out[#out + 1] = (" %9.5f%9.5f%9.5f%9.5f%10.6f%10.6f%10.6f%10.4f%10.4f%9.5f%9.5f%9.5f"):format(
        foil.s[i], foil.x[i], foil.y[i], ue, ds, th, cf, hk, hs, th * ue * ue, ds * ue, ts * ue * ue * ue)
    end
    for i = n + 1, n + v.nw do
      local ibl = v.iblte[2] + i - n
      local ds, th = v.dstr[2][ibl], v.thet[2][ibl]
      local ue = ue_of(v.uedg[2][ibl])
      local amsq = ue * ue * hstinv / (0.4 * (1.0 - 0.5 * ue * ue * hstinv))
      local hk = hkin(ds / th, amsq)
      out[#out + 1] = (" %9.5f%9.5f%9.5f%9.5f%10.6f%10.6f%10.6f%10.4f"):format(
        foil.s[i], foil.x[i], foil.y[i], ue, ds, th, 0.0, hk)
    end
    write_out(path, out, ("the boundary layer at %d points"):format(n + v.nw))
  end

  local function show()
    if not foil then return say("no airfoil") end
    say(("%s: %d nodes, chord %.5f, LE at (%.5f, %.5f), TE at (%.5f, %.5f), %s"):format(
        foil.name, foil.n, foil.chord, foil.xle, foil.yle, foil.xte, foil.yte,
        foil.sharp and "sharp TE" or ("blunt TE, gap %.5f"):format(foil.dste)))
    say(("Mach %.3f, moment reference (%.4f, %.4f), paneling %d nodes%s"):format(
        mach, xref, yref, params.npan, polar and (", polar to " .. polar) or ""))
    if visc then
      say(("viscous: Re %.0f, Ncrit %.2f, forced transition x/c %.3f top, %.3f bottom, %d iterations"):format(
          re, ncrit, xtr_top, xtr_bot, itmax))
    else
      say("inviscid" .. (re and (" (Re %.0f when viscous)"):format(re) or ""))
    end
  end

  local commands = {
    naca = function(w)
      local x, y, n, name = naca.section(w[2])
      need(x, y)
      buffer = {x = x, y = y, n = n, name = name}
      local f, warn = panel.pangen(buffer, params)
      current(f, "paneled")
      if warn then say("warning: " .. warn) end
    end,
    load = function(w)
      local path = need(w[2], "load <file|name>")
      local text, err = files.read(path)
      local digits = path:lower():match("^naca(%d%d%d%d%d?)$")
      if text then
        local b, why = panel.parse(text, path:match("([^/]+)$"))
        buffer = need(b, path .. ": " .. tostring(why))
      elseif digits then
        local x, y, n, name = naca.section(digits)
        need(x, y)
        buffer = {x = x, y = y, n = n, name = name}
      else
        need(airfoil, path .. ": " .. tostring(err) .. " (and no airfoil database installed)")
        need(airfoil.name(path) or airfoil.builtin(path:lower()), tostring(err))
        local a, why = airfoil.load(path)
        if not a and airfoil.name(path) then
          why = path .. ": no such file, nor in the airfoil database (" .. airfoil.dir() .. ")"
        end
        need(a, why)
        buffer = {x = a.x, y = a.y, n = a.n, name = a.name}
      end
      autopane("paneled")
    end,
    cadd = function(w)
      need(buffer, "no airfoil: 'naca <digits>' or 'load <file>'")
      local xmin, xmax = buffer.x[1], buffer.x[1]
      for i = 2, buffer.n do
        xmin, xmax = math.min(xmin, buffer.x[i]), math.max(xmax, buffer.x[i])
      end
      local atol = w[2] and num(w[2], "cadd [<deg> [<x1> <x2>]]")
        or 0.5 * math.abs((panel.cang(buffer.x, buffer.y, buffer.n)))
      need(atol > 0, "the corner angle is positive")
      local x1, x2 = xmin - 0.1 * (xmax - xmin), xmax + 0.1 * (xmax - xmin)
      if w[3] then
        x1, x2 = num(w[3], "cadd <deg> <x1> <x2>"), num(w[4], "cadd <deg> <x1> <x2>")
      end
      local x, y, n = refine.cadd(buffer.x, buffer.y, buffer.n, atol, x1, x2)
      say(("%d points added at corners over %.2f degrees"):format(n - buffer.n, atol))
      buffer = {x = x, y = y, n = n, name = buffer.name}
      autopane("refined and paneled")
    end,
    pane = function(w)
      need(buffer, "no airfoil: 'naca <digits>' or 'load <file>'")
      if w[2] then
        local n = math.tointeger(tonumber(w[2]))
        need(n and n >= 20 and n <= 360, "the number of nodes is a whole number from 20 to 360")
        params.npan = n
      end
      local f, warn = panel.pangen(buffer, params)
      current(f, "paneled")
      if warn then say("warning: " .. warn) end
    end,
    save = function(w)
      need(foil, "no airfoil")
      save_coords(need(w[2], "save <file>"))
    end,
    show = show,
    mach = function(w)
      local m = num(w[2], "mach <M>")
      need(m >= 0 and m < 1, "the Mach number is from 0 to below 1")
      settable("the Mach number")
      mach, solved = m, false
    end,
    visc = function(w)
      settable("viscous or inviscid")
      if w[2] then
        local r = num(w[2], "visc <Re>")
        need(r > 0, "the Reynolds number is positive")
        re = r
      end
      if not visc then need(re, "visc <Re>: no Reynolds number yet") end
      visc, solved, vchanged = not visc, false, true
      say(visc and ("viscous, Re = %.0f"):format(re) or "inviscid")
    end,
    re = function(w)
      local r = num(w[2], "re <Re>")
      need(r > 0, "the Reynolds number is positive")
      settable("the Reynolds number")
      re, solved, vchanged = r, false, true
    end,
    ncrit = function(w)
      local v = num(w[2], "ncrit <N>")
      need(v > 0, "Ncrit is positive")
      settable("Ncrit")
      ncrit, vchanged = v, true
    end,
    xtr = function(w)
      local t, b = num(w[2], "xtr <top> <bottom>"), num(w[3], "xtr <top> <bottom>")
      need(t >= 0 and t <= 1 and b >= 0 and b <= 1, "transition x/c is from 0 to 1")
      settable("forced transition")
      xtr_top, xtr_bot, vchanged = t, b, true
    end,
    iter = function(w)
      local n = math.tointeger(tonumber(w[2]))
      need(n and n >= 1, "iter <n>: a whole number of at least 1")
      itmax = n
    end,
    init = function()
      if st then viscous.reset(st) end
      say("the boundary layers will start afresh at the next point")
    end,
    xycm = function(w)
      xref, yref = num(w[2], "xycm <x> <y>"), num(w[3], "xycm <x> <y>")
      solved = false
    end,
    alfa = function(w) alfa(num(w[2], "alfa <degrees>")) end,
    cl = function(w) cl(num(w[2], "cl <CL>")) end,
    aseq = function(w) sequence(w, "alfa") end,
    cseq = function(w) sequence(w, "cl") end,
    pacc = function(w)
      if not w[2] then
        if polar then say("polar " .. polar .. " closed") end
        polar = nil
        return
      end
      need(foil, "no airfoil")
      polar_header(w[2])
      polar = w[2]
      say("adding points to " .. polar)
    end,
    cpwr = function(w) cpwr(w[2]) end,
    dump = function(w) dump(w[2]) end,
    help = function() for line in HELP:gmatch("[^\n]+") do say(line) end end,
  }

  local function run(line)
    local w = {}
    for word in line:gmatch("%S+") do w[#w + 1] = word end
    if #w == 0 then return true end
    local name = w[1]:lower()
    if name == "quit" or name == "q" then return false end
    local cmd = commands[name]
    if not cmd then
      say("unknown command '" .. w[1] .. "': 'help' lists them")
      return true
    end
    local ok, err = pcall(cmd, w)
    if not ok then
      if type(err) == "table" then
        say(err[1])
      elseif tostring(err):find("not enough memory") then
        st, solved = nil, false
        collectgarbage("collect")
        say("not enough memory: on the board run 'lua -p -m 4M foil.lua', or 'pane' with fewer nodes")
      else
        error(err, 0)
      end
    end
    return true
  end

  if args and args[1] then run("load " .. args[1]) end
  while true do
    local line = ask("foil> ")
    if not line or not run(line) then break end
  end
end
