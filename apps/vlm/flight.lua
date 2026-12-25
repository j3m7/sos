-- flight.lua: the commands about mass and motion: mass files, run case files and their
-- parameters, trim setups, eigenmodes. AVL's names, from its top menu (MASS, MSHO, MSET, CASE),
-- OPER (M, C1, C2, #) and MODE (N, S, W). Loaded by cli.lua at the first of them.
--
-- `cli`: what the commands share with cli.lua: g, G as fields; rc() and use(rc) read and set the
-- current run case; solve(rc, niter) solves it (returning the state, forces and a message), and
-- solved() is the state and forces it left, if nothing changed since; reset() puts the state at
-- zero; finds_speed(): does solving give the speed?; need, num, say.
local files = require("fs")
local mass = require("mass")

return function(cli)
  local need, num, say = cli.need, cli.num, cli.say
  local g = cli.g
  local units = mass.new()
  local runs, irun = { cli.rc() }, 1     -- the run cases, and the current one's number
  local have_mass = false

  local function show(text) say((text:gsub("\n$", ""))) end

  -- the current run case, with its parameters
  local function current()
    local rc = cli.rc()
    runs[irun] = rc
    return mass.defaults(rc, units)
  end

  local function select(i)
    current()
    need(runs[i], "no run case " .. tostring(i) .. ": 1 to " .. #runs)
    irun = i
    cli.use(mass.defaults(runs[i], units))
  end

  local function list()
    for i, rc in ipairs(runs) do
      say((" %s%3d: %s"):format(i == irun and ">" or " ", i, (rc.title:gsub("^%s+", ""))))
    end
  end

  -- The run cases a command's argument names: a number, 0 for all, nothing for the current one.
  local function chosen(w)
    current()
    if not w then return irun, irun end
    local i = need(math.tointeger(tonumber(w)), "a run case's number, or 0 for all")
    if i == 0 then return 1, #runs end
    need(runs[i], "no run case " .. i .. ": 1 to " .. #runs)
    return i, i
  end

  -- Run case i solved: its state and forces; or nothing, and the reason said.
  local function solved(i)
    select(i)
    local rc = runs[i]
    local why = not mass.wellposed(rc) and "** Skipping ill-posed run case: a constraint is used twice"
      or not cli.finds_speed() and require("mode").missing(rc)
    if why then return say(why) end
    local s, r, msg = cli.solve(rc, 10)
    why = msg or require("mode").missing(rc)
    if why then return say(why) end
    return s, r
  end

  -- Run case i solved, and its modes kept in it: whether it could.
  local function eigenmodes(i)
    local mode = require("mode")
    local rc = runs[i]
    rc.modes = nil
    local s, r = solved(i)
    if s then
      local why
      rc.modes, why = mode.eigsol(g, rc, units, (mode.sysmat(g, s, r, rc, units)))
      if why then say("** " .. why) end
    end
    if not rc.modes then say("Eigenmodes not computed for run case " .. i) end
    return rc.modes
  end

  local C = {}

  function C.mass(w)
    local path = need(w[2], "mass <file>")
    local text = need(files.read(path), "cannot read " .. path)
    local u, notes = mass.read(text)
    need(u, path .. ": " .. tostring(notes))
    units, have_mass = u, true
    mass.apparent(g, units)
    for _, m in ipairs(notes) do say("  " .. m) end
    show(mass.show(g, units))
    say("'mset' puts this mass, CG, inertia, gravity and density in the run case ('mset 0': in all)")
  end

  function C.msho() show(mass.show(g, units)) end

  function C.mset(w)
    need(have_mass, "no mass file read: 'mass <file>'")
    local i1, i2 = chosen(w[2])
    for i = i1, i2 do
      mass.put(mass.defaults(runs[i], units), units)
      runs[i].modes = nil
    end
    cli.use(runs[irun])
  end

  -- a run case file (case <file>)
  function C.runfile(w)
    local text = need(files.read(w[2]), "cannot read " .. w[2])
    current()
    local new = {}
    for i, rc in ipairs(runs) do
      local c = {}
      for k, v in pairs(rc) do c[k] = v end
      c.icon, c.conval = table.move(rc.icon, 1, #rc.icon, 1, {}), table.move(rc.conval, 1, #rc.conval, 1, {})
      c.modes = nil
      new[i] = c
    end
    local notes, why = mass.readruns(text, new, g, function()
      return mass.defaults(require("oper").runcase(g), units)
    end)
    need(notes, w[2] .. ": " .. tostring(why))
    runs = new
    cli.reset()                              -- the state at zero, as AVL's CASE
    cli.use(runs[irun])
    for _, m in ipairs(notes) do say("  " .. m) end
    say("run cases read:")
    list()
  end

  function C.number(w)
    select(math.tointeger(tonumber(w[1])))
    list()
  end

  function C.m(w)
    local rc = current()
    if not w[2] then
      say((" Parameters of run case %d/%d:  %s"):format(irun, #runs, (rc.title:gsub("^%s+", ""))))
      return show(mass.menu(rc, units))
    end
    local x = num(w[3], "m <key> <value>: 'm' lists the keys")
    need(mass.set(rc, w[2], x))
    cli.use(rc)
  end

  local function trim(k)
    return function(w)
      local rc = current()
      local ok, why = mass.trim(g, rc, units, k, table.move(w, 2, #w, 1, {}))
      cli.use(rc)
      need(ok, why)
      show(mass.trimmenu(rc, units, k))
    end
  end
  C.c1, C.c2 = trim(1), trim(2)

  function C.n(w)
    local i1, i2 = chosen(w[2])
    local back = irun
    for i = i1, i2 do
      if eigenmodes(i) then show(require("mode").outmodes(i, runs[i].title, runs[i].modes)) end
    end
    if i1 ~= i2 then select(back) end
  end

  function C.s(w)
    local rc = current()
    local mode = require("mode")
    local st, r = cli.solved()
    if not r or mode.missing(rc) then st, r = solved(irun) end
    if not r then return end
    local text = mode.outsys(g, mode.sysmat(g, st, r, rc, units))
    if not w[2] then return show(text) end
    need(files.write(w[2], text), "cannot write " .. w[2])
    say("written to " .. w[2])
  end

  function C.w(w)
    local path = need(w[2], "w <file>")
    current()
    local any = false
    for _, rc in ipairs(runs) do any = any or rc.modes end
    need(any, "no eigenmodes yet: 'n'")
    need(files.write(path, require("mode").eigfile(g.title, runs)), "cannot write " .. path)
    say("written to " .. path)
  end

  return C
end
