-- The commands. `ask(prompt)` returns a line or nil at the end of input, `say(text)` prints a line:
-- the board passes sos.input and print, the tests pass a script of lines. Commands follow AVL's
-- OPER menu, on one prompt with loading.
local avlfile = require("avlfile")
local oper = require("oper")
local output = require("output")
local files = require("fs")

local HELP = [[
load <file>          an AVL configuration (.avl); airfoil files are looked for as named, beside
                     it, then in the airfoil database. Or a geom configuration (.json), with
                     its run cases and foil's polars for the profile drag
cases                a geom configuration's run cases and their results
run <case>|all [again]  solve a case's points, each stored as it is solved in <config>.results/
                     (a stopped run goes on from there; "again" starts afresh)
case <name>          take a run case's settings (speed, air, CG, constraints) for x
polars [<job file>]  the airfoil polars the cases need; the missing ones written as foil's job
wavl <file>          write the geom configuration as an AVL file
<var> <con> <value>  set a variable by a constraint, as AVL's OPER: "a a 5" (alpha 5 degrees),
                     "a c 0.5" (alpha for CL 0.5), "d1 pm 0" (control 1 for zero pitch moment)
                     variables: a alpha, b beta, r roll rate, p pitch rate, y yaw rate, d<n>
                     constraints: a b r p y as the variables (degrees, pb/2V, qc/2V, rb/2V),
                     c CL, s CY, rm pm ym roll, pitch, yaw moments, d<n> control n's deflection
<var> <value>        the variable held at the value ("a 5", "d2 -3")
case                 the run case's constraints and settings
mach <M>             Mach number
ref <x> <y> <z>      moment reference point (from the file)
cd0 <CD>             drag coefficient added to the total (the file's CDp)
x                    solve the run case
ft [<file>]          total forces (to a file: AVL's machine-readable layout)
st [<file>]          stability derivatives
fs [<file>]          surface and strip forces
hm [<file>]          control hinge moments
fb [<file>]          body forces
mass <file>          read a mass file (AVL's .mass): mass, CG, inertia, units; msho shows it
mset [<n>|0]         put it in the run case (in run case n; 0: in all)
case <file>          read AVL's run cases (.run); a number alone takes that run case
m [<key> <value>]    the run case's parameters, or one set: speed, bank, mass, inertia, CG ...
c1 [<key> <value> ..]  level or banked flight: speed from mass and CL (or CL from speed), and the
                     turn's rates: "c1 b 20 c 0.7"; c2 the same for a steady pull-up
n [<n>|0]            eigenmodes of the run case (of run case n; 0: of all): solves it first
s [<file>]           the system matrix behind them
w <file>             the eigenvalues, to a file
help   quit]]

local VARS = { a = 1, b = 2, r = 3, p = 4, y = 5 }

-- geom configurations: their modules, loaded when one is
local function geomlib()
  local lib = {store = require("store"), fromgeom = require("fromgeom"), cases = require("cases"),
               polars = require("polars")}
  local ok, m = pcall(require, "airfoil")
  lib.airfoil = ok and m or nil
  ok, m = pcall(require, "naca")
  lib.naca = ok and m or nil
  return lib
end

return function(ask, say, args)
  local g, s, rc, r, d             -- configuration, state, run case, forces, derivatives
  local F                          -- flight.lua's commands, for this configuration
  local G                          -- a geom configuration: {lib, cfg, path, ctx, text, current}

  local function need(ok, err)
    if not ok then error({ err }, 0) end
    return ok
  end
  local function num(w, what) return need(w and tonumber(w), what) end
  local function loaded() return need(g, "no configuration: 'load <file>'") end
  local function solved() loaded() return need(r, "not solved yet: 'x'") end

  -- variable index from a name: a b r p y, d<n>
  local function variable(w)
    loaded()
    local iv = VARS[w]
    local n = tonumber(w:match("^d(%d+)$") or "")
    if n and n >= 1 and n <= g.ncontrol then iv = oper.IVTOT + n end
    return iv
  end
  local function constraint(w)
    local n = tonumber(w:match("^d(%d+)$") or "")
    if n then return n >= 1 and n <= g.ncontrol and oper.ICTOT + n or nil end
    for ic, key in ipairs(oper.CONKEY) do if key == w:upper() then return ic end end
  end
  local function varname(iv)
    return oper.VARNAM[iv] or g.dname[iv - oper.IVTOT]
  end
  local function conname(ic)
    return oper.CONNAM[ic] or g.dname[ic - oper.ICTOT]
  end

  local function load(path)
    local cfg, err, geo
    if path:match("%.json$") then
      local lib = geomlib()
      local conf, why = lib.store.load(path)
      need(conf, why)
      local text, notes, meta = lib.fromgeom.avl(conf, {airfoil = lib.airfoil, naca = lib.naca})
      need(text, conf.name .. ": " .. tostring(notes))
      cfg, err = avlfile.parse(text, files.read)
      need(cfg, err)
      geo = {lib = lib, cfg = conf, path = path, text = text, meta = meta, notes = notes}
    else
      cfg, err = avlfile.load(path, files.read)
      need(cfg, err)
    end
    g, r, d, G, F = cfg, nil, nil, nil, nil
    s, rc = oper.prepare(g)
    local bodies = g.nbody > 0 and (", %d %s"):format(g.nbody, g.nbody == 1 and "body" or "bodies") or ""
    say(("%s: %d surfaces, %d strips, %d vortices, %d controls%s"):format(g.title, g.nsurf,
      g.nstrip, g.nvor, g.ncontrol, bodies))
    for _, m in ipairs(g.warnings) do say("  " .. m) end
    for n = 1, g.ncontrol do say(("  d%d  %s"):format(n, g.dname[n])) end
    if geo then
      G = geo
      for _, m in ipairs(geo.notes) do say("  " .. m) end
      geo.ctx = {g = g, s = s, meta = geo.meta, cfg = geo.cfg, path = path, airfoil = geo.lib.airfoil,
                 read = files.read, ncrit = geo.cfg.vlm and geo.cfg.vlm.ncrit or 9, cache = {},
                 files = files, json = geo.lib.store.json}
      local n = geo.cfg.cases and #geo.cfg.cases or 0
      say(("  %d run case%s%s"):format(n, n == 1 and "" or "s", n > 0 and ": 'cases'" or ""))
      if not geo.lib.airfoil then say("  the airfoil database isn't installed: no profile drag") end
    end
  end

  local function geom() return need(G, "not a geom configuration: 'load <file.json>'") end
  local function find_case(name)
    local c = geom().lib and require("config").case(G.cfg, name)
    return need(c, "no case '" .. tostring(name) .. "': 'cases' lists them")
  end

  -- Solves run case rc, saying AVL's iteration lines when it trims: the forces and a message;
  -- with a geom case taken, that case's record too.
  local function solve(niter)
    if g.amach ~= rc.mach then
      say(("setting up the lattice (%d vortices) ..."):format(g.nvor))
    end
    local trimmed = false
    for iv = 1, oper.IVTOT + g.ncontrol do
      if rc.icon[iv] ~= (iv <= oper.IVTOT and iv or iv - oper.IVTOT + oper.ICTOT) then trimmed = true end
    end
    local res, msg, rec
    if G and G.current then
      G.ctx.s = s
      rec, res = G.lib.cases.point(G.ctx, G.current, rc, trimmed and say or nil)
      msg = rec.msg
    else
      res, msg = oper.exec(g, s, rc, niter, trimmed and say or nil)
    end
    r, d = res, nil
    if msg then r = nil else rc.cl = r.cltot end
    return r, msg, rec
  end

  local function exec()
    loaded()
    local t0 = files.clock()
    local _, msg, rec = solve(20)
    if msg then return say(msg) end
    say((output.outtot(g, s, r, rc):gsub("\n$", "")))
    if rec then say(G.lib.cases.line(G.current, rec)) end
    say(("solved in %.1f s"):format(files.clock() - t0))
  end

  local function derivs()
    if not d then d = oper.derivatives(g, s, r) end
    return d
  end

  local function report(w, screen, file)
    solved()
    if w[2] then
      need(files.write(w[2], file()), "cannot write " .. w[2])
      say("written to " .. w[2])
    else
      say((screen():gsub("\n$", "")))
    end
  end

  local function setvar(w)
    loaded()
    local iv = need(variable(w[1]:lower()), "unknown variable '" .. w[1] .. "': 'help'")
    local ic, val
    if w[3] then
      ic = need(constraint(w[2]:lower()), "unknown constraint '" .. w[2] .. "': 'help'")
      val = num(w[3], "a number after the constraint")
    else
      ic = iv <= oper.IVTOT and iv or iv - oper.IVTOT + oper.ICTOT
      val = num(w[2], "<var> <value>, or <var> <constraint> <value>")
    end
    for jv = 1, oper.IVTOT + g.ncontrol do
      if jv ~= iv and rc.icon[jv] == ic then
        need(false, ("%s is already set by %s"):format(conname(ic), varname(jv)))
      end
    end
    rc.icon[iv], rc.conval[ic] = ic, val
    r, d = nil, nil
  end

  -- flight.lua's command `name`
  local function flight(name)
    return function(w)
      loaded()
      F = F or require("flight")({
        g = g, need = need, num = num, say = say,
        rc = function() return rc end,
        use = function(c) rc, r, d = c, nil, nil end,
        -- a run case file's cases take the place of a geom case
        reset = function()
          s = oper.state(g)
          if G then G.ctx.s, G.current = s, nil end
        end,
        -- a geom case with a mass and no speed: solving it finds the speed
        finds_speed = function() return G and G.current and G.current.mass and not G.current.speed end,
        solved = function() return s, r end,
        solve = function(c, niter)
          rc = c
          local _, msg, rec = solve(niter)
          if rec and rec.speed and not G.current.speed then rc.vee = rec.speed end
          return s, r, msg
        end,
      })
      F[name](w)
    end
  end

  local commands = {
    load = function(w) load(need(w[2], "load <file>")) end,
    x = exec,
    ft = function(w)
      report(w, function() return output.outtot(g, s, r, rc) end,
        function() return output.mrftot(g, s, r, rc, "TOT") end)
    end,
    st = function(w)
      report(w, function() return output.outst(g, s, r, rc, derivs()) end,
        function() return output.mrfst(g, s, r, rc, derivs()) end)
    end,
    fs = function(w)
      report(w, function() return output.outstrp(g, s, r) end,
        function() return output.mrfstrp(g, s, r) end)
    end,
    fb = function(w)
      if g and g.nbody == 0 then return say("no bodies in this configuration") end
      report(w, function() return output.outbody(g, r) end,
        function() return output.mrfbody(g, s, r) end)
    end,
    hm = function(w)
      report(w, function() return output.outhinge(g, s, r) end,
        function() return output.mrfhinge(g, r) end)
    end,
    cases = function()
      geom()
      local list = G.cfg.cases or {}
      if #list == 0 then say("no run cases: geom adds them") return end
      local dir = G.lib.cases.dir(G.path)
      for _, c in ipairs(list) do
        local rc1, sweep = G.lib.cases.runcase(g, c, g.xyzref0)
        local n = sweep and #sweep.points or 1
        local st = rc1 and G.lib.cases.status(files, G.ctx.json, dir, G.cfg, c, n) or tostring(sweep)
        local how = c.speed and ("%g m/s"):format(c.speed) or c.mass and ("%g kg"):format(c.mass) or "no speed"
        say(("  %-12s %-10s %3d point%s  %s"):format(c.name, how, n, n == 1 and " " or "s", st))
      end
    end,
    run = function(w)
      geom()
      local name = need(w[2], "run <case>|all [again]")
      local list = name == "all" and (G.cfg.cases or {}) or { find_case(name) }
      G.ctx.s = s
      for _, c in ipairs(list) do
        local t0 = files.clock()
        local n, why = G.lib.cases.run(G.ctx, c, say, w[3] == "again")
        need(n, why)
        say(("%s: %d point%s solved in %.1f s, in %s/%s.json"):format(c.name, n, n == 1 and "" or "s",
          files.clock() - t0, G.lib.cases.dir(G.path), c.name))
      end
      r, d = nil, nil
    end,
    polars = function(w)
      geom()
      need(G.lib.airfoil, "the airfoil database isn't installed")
      G.ctx.s = s
      local list, solved = G.lib.cases.needed(G.ctx, G.cfg.cases or {}, say)
      need(list, solved)
      r, d = nil, nil
      local missing = {}
      for _, p in ipairs(list) do
        local c, why = G.lib.polars.load(G.lib.airfoil, files.read, p[1], p[2], p[3], p[4], G.ctx.cache)
        if not c then
          missing[#missing + 1] = p
          say(("  %-10s Re %-8d Ncrit %g Mach %.2f  %s"):format(p[1], p[2], p[3], p[4], why))
        end
      end
      say(("%d polars needed, %d in the database, %d missing%s"):format(#list, #list - #missing, #missing,
        solved > 0 and (" (%d points solved for their CL)"):format(solved) or ""))
      if #missing == 0 then return end
      local job = w[2] or (G.path:gsub("%.json$", "") .. ".polars")
      need(files.write(job, G.lib.polars.job(missing)), "cannot write " .. job)
      say(("written to %s: run foil-polars %s"):format(job, job))
    end,
    wavl = function(w)
      geom()
      local path = need(w[2], "wavl <file>")
      need(files.write(path, G.text), "cannot write " .. path)
      say("written to " .. path)
    end,
    case = function(w)
      if w[2] and (not G or w[2]:find("%.run$")) then return flight("runfile")(w) end
      if w[2] then
        local c = find_case(w[2])
        local rc1, sweep = G.lib.cases.runcase(g, c, g.xyzref0)
        need(rc1, sweep)
        if sweep then rc1.conval[sweep.ic] = sweep.points[1] end
        rc, r, d, G.current = rc1, nil, nil, c
        local rho, nu = G.lib.cases.air(c)
        rc.rho, rc.vee, rc.mass, rc.gee = rho, c.speed or 0.0, c.mass, G.lib.cases.G0
        say(("%s: %s, rho %.4f, nu %.3e%s"):format(c.name, c.speed and ("%g m/s"):format(c.speed)
          or c.mass and ("%g kg"):format(c.mass) or "no speed", rho, nu,
          sweep and (", its sweep's first point, %s %g"):format(sweep.key, sweep.points[1]) or ""))
        return
      end
      loaded()
      for iv = 1, oper.IVTOT + g.ncontrol do
        local ic = rc.icon[iv]
        say(("  %-12s -> %-12s = %g"):format(varname(iv), conname(ic), rc.conval[ic]))
      end
      say(("  Mach %g   ref %g %g %g   CD0 %g"):format(rc.mach, rc.xcg, rc.ycg, rc.zcg, rc.cd0))
    end,
    mach = function(w)
      loaded()
      local m = num(w[2], "mach <M>")
      need(m >= 0 and m < 1, "Mach is from 0 to below 1")
      rc.mach, r, d = m, nil, nil
    end,
    ref = function(w)
      loaded()
      rc.xcg = num(w[2], "ref <x> <y> <z>")
      rc.ycg = num(w[3], "ref <x> <y> <z>")
      rc.zcg = num(w[4], "ref <x> <y> <z>")
      r, d = nil, nil
    end,
    cd0 = function(w)
      loaded()
      rc.cd0, r, d = num(w[2], "cd0 <CD>"), nil, nil
    end,
    mass = flight("mass"), msho = flight("msho"), mset = flight("mset"), m = flight("m"),
    c1 = flight("c1"), c2 = flight("c2"), n = flight("n"), s = flight("s"), w = flight("w"),
    help = function() for line in HELP:gmatch("[^\n]+") do say(line) end end,
  }

  local function run(line)
    local w = {}
    for word in line:gmatch("%S+") do w[#w + 1] = word end
    if #w == 0 then return true end
    local name = w[1]:lower()
    if name == "quit" or name == "q" then return false end
    local cmd = commands[name]
    if name:match("^%d+$") then cmd = flight("number") end
    if not cmd and (VARS[name] or name:match("^d%d+$")) then cmd = setvar end
    if not cmd then
      say("unknown command '" .. w[1] .. "': 'help' lists them")
      return true
    end
    local ok, err = pcall(cmd, w)
    if not ok then
      if type(err) == "table" then
        say(err[1])
      elseif tostring(err):find("not enough memory") then
        if g then g.amach, g.aicn, g.wvx, g.wvy, g.wvz = nil, nil, nil, nil, nil end
        r, d = nil, nil
        collectgarbage("collect")
        say("not enough memory: on the board run 'lua -p -m 7M ~/bin/vlm <file>', or use fewer vortices")
      else
        error(err, 0)
      end
    end
    return true
  end

  if args and args[1] then run("load " .. args[1]) end
  while true do
    local line = ask("vlm> ")
    if not line or not run(line) then break end
  end
end
