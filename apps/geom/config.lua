-- A configuration (geom/DESIGN.md, format 2) and every change to it. In memory it has the
-- file's shape (§12): only what was entered, a missing key the default or inherited. Every
-- change goes through a function here, and loading rebuilds through the same functions, so a
-- file can't bring in what they refuse. Lengths in metres, angles in degrees. No sos.* calls.
local M = {}

M.FORMAT = 2
M.ALIGN = {le = -0.25, qc = 0, te = 0.75}
M.SPACINGS = {uniform = 0, cosine = 1, ["sine-root"] = 2, ["sine-tip"] = -2}
M.PANEL_FIELDS = {"span", "sweep", "dihedral", "twist", "chord", "airfoil"}
M.REF_FIELDS = {"area", "chord", "span", "x", "y", "z"}

local function finite(v)
  return type(v) == "number" and v == v and v ~= math.huge and v ~= -math.huge
end
M.finite = finite

local function valid_name(name)
  return type(name) == "string" and #name <= 24 and name:match("^[%w_%-]+$") ~= nil
end
local NAME_RULE = "a name is up to 24 letters, digits, - and _"

-- An airfoil setting: a database or built-in name (lower case), or nil and why.
local function airfoil_name(v)
  if type(v) ~= "string" or not v:match("^[%w._%-]+$") or v:match("^%.") then
    return nil, "an airfoil is a name of letters, digits, '.', '_' and '-'"
  end
  return v:lower()
end

local function copy(v)
  if type(v) ~= "table" then return v end
  local t = {}
  for k, x in pairs(v) do t[k] = copy(x) end
  return t
end
M.copy = copy

function M.new(name)
  if not valid_name(name) then return nil, NAME_RULE end
  return {format = M.FORMAT, name = name, surfaces = {}}
end

function M.rename(cfg, name)
  if not valid_name(name) then return nil, NAME_RULE end
  cfg.name = name
  return true
end

-- The surface called name, and its position.
function M.surface(cfg, name)
  for i, s in ipairs(cfg.surfaces) do if s.name == name then return s, i end end
end

local function need(cfg, name)
  local s, i = M.surface(cfg, name)
  if not s then return nil, "no surface " .. tostring(name) end
  return s, i
end

-- Settings with their defaults applied.
function M.mirrored(s) return s.mirror ~= false end
function M.inverted(s) return s.inverted == true end

-- Surfaces --------------------------------------------------------------------------------------

-- A new surface, fixed at (x, y, z) (default the origin), with one panel of the given span and
-- tip chord when both are given. At index `at` (default the end).
function M.surface_add(cfg, name, at)
  if not valid_name(name) then return nil, NAME_RULE end
  if M.surface(cfg, name) then return nil, "surface " .. name .. " exists already" end
  local s = {name = name, at = {x = 0, y = 0, z = 0}, panels = {}}
  table.insert(cfg.surfaces, at or #cfg.surfaces + 1, s)
  return s
end

local function children(cfg, name)
  local out = {}
  for _, c in ipairs(cfg.surfaces) do
    if c.attach and c.attach.to == name then out[#out + 1] = c end
  end
  return out
end
M.children = children

function M.surface_rename(cfg, old, new)
  local s, err = need(cfg, old)
  if not s then return nil, err end
  if old == new then return true end
  if not valid_name(new) then return nil, NAME_RULE end
  if M.surface(cfg, new) then return nil, "surface " .. new .. " exists already" end
  s.name = new
  for _, c in ipairs(children(cfg, old)) do c.attach.to = new end
  if cfg.main == old then cfg.main = new end
  local vs = cfg.vlm and cfg.vlm.surfaces
  if vs and vs[old] then vs[new], vs[old] = vs[old], nil end
  return true
end

function M.surface_del(cfg, name)
  local s, i = need(cfg, name)
  if not s then return nil, i end
  local kids = children(cfg, name)
  if #kids > 0 then
    return nil, kids[1].name .. " is attached to " .. name
  end
  table.remove(cfg.surfaces, i)
  if cfg.main == name then cfg.main = nil end
  local vs = cfg.vlm and cfg.vlm.surfaces
  if vs then
    vs[name] = nil
    if not next(vs) then cfg.vlm.surfaces = nil end
    if not next(cfg.vlm) then cfg.vlm = nil end
  end
  return true
end

function M.set_flag(cfg, name, flag, on)
  local s, err = need(cfg, name)
  if not s then return nil, err end
  if flag ~= "mirror" and flag ~= "inverted" then return nil, "a surface's flags are mirror and inverted" end
  if on ~= nil and type(on) ~= "boolean" then return nil, "on or off" end
  s[flag] = on
  return true
end

-- Placing a surface (§2) ------------------------------------------------------------------------

function M.set_at(cfg, name, x, y, z)
  local s, err = need(cfg, name)
  if not s then return nil, err end
  if not (finite(x) and finite(y) and finite(z)) then return nil, "x, y and z are numbers" end
  s.at, s.attach = {x = x, y = y, z = z}, nil
  return true
end

-- Attaches surface `name` to station `station` (nil: the tip) of `to`, aligned le, qc or te
-- (nil: qc), offset {x, y, z} (nil: none). The parent must come before it.
function M.set_attach(cfg, name, to, station, align, offset)
  local s, i = need(cfg, name)
  if not s then return nil, i end
  local p, j = M.surface(cfg, to)
  if not p then return nil, "no surface " .. tostring(to) end
  if p == s then return nil, "a surface can't be attached to itself" end
  if j > i then return nil, to .. " comes after " .. name .. ": a parent comes before its children" end
  if station ~= nil then
    if math.type(station) ~= "integer" or station < 0 then
      return nil, "a station is a whole number from 0 (the root)"
    end
    if station > #p.panels then
      return nil, to .. " has stations 0 to " .. #p.panels
    end
  end
  if align ~= nil and not M.ALIGN[align] then return nil, "align is le, qc or te" end
  if offset ~= nil then
    if type(offset) ~= "table" then return nil, "the offset is x, y, z" end
    for k in pairs(offset) do
      if k ~= "x" and k ~= "y" and k ~= "z" then return nil, "the offset is x, y, z" end
    end
    for _, k in ipairs({"x", "y", "z"}) do
      if offset[k] ~= nil and not finite(offset[k]) then return nil, "the offset is x, y, z" end
    end
  end
  s.at = nil
  s.attach = {to = to, station = station, align = align, offset = copy(offset)}
  return true
end

-- The root: chord, twist, airfoil; nil clears it (back to inheriting, or the default).
function M.set_root(cfg, name, field, value)
  local s, err = need(cfg, name)
  if not s then return nil, err end
  if value ~= nil then
    if field == "chord" then
      if not finite(value) or value <= 0 then return nil, "the chord is a number above 0" end
    elseif field == "twist" then
      if not finite(value) then return nil, "the twist is a number" end
    elseif field == "airfoil" then
      local v, why = airfoil_name(value)
      if not v then return nil, why end
      value = v
    else
      return nil, "the root has chord, twist and airfoil"
    end
  elseif field ~= "chord" and field ~= "twist" and field ~= "airfoil" then
    return nil, "the root has chord, twist and airfoil"
  end
  s.root = s.root or {}
  s.root[field] = value
  if not next(s.root) then s.root = nil end
  return true
end

-- Panels (§3) -----------------------------------------------------------------------------------

-- Checks one panel field's value; the value as stored, or nil and why.
local function panel_value(field, v, last)
  if field == "span" or field == "chord" then
    if not finite(v) or v <= 0 then return nil, "the " .. field .. " is a number above 0" end
  elseif field == "sweep" then
    if not finite(v) or v <= -90 or v >= 90 then return nil, "the sweep is between -90 and 90" end
  elseif field == "dihedral" then
    if not finite(v) or v < -180 or v > 180 then return nil, "the dihedral is from -180 to 180" end
  elseif field == "twist" then
    if not finite(v) then return nil, "the twist is a number" end
  elseif field == "airfoil" then
    if v == "interpolated" then
      if last then return nil, "the tip can't be interpolated: there's no station after it" end
      return v
    end
    if v == "previous" then return nil end
    return airfoil_name(v)
  else
    return nil, "a panel has " .. table.concat(M.PANEL_FIELDS, ", ")
  end
  return v
end

-- Moves the settings keyed by panel number in every scope, and the attachments by station
-- number, for a panel inserted (d = 1) or removed (d = -1) at k on surface `name`.
local function renumber(cfg, name, k, d)
  local vs = cfg.vlm and cfg.vlm.surfaces and cfg.vlm.surfaces[name]
  if vs and vs.panels then
    local old, new = vs.panels, {}
    for key, v in pairs(old) do
      local n = tonumber(key)
      if n < k then new[key] = v
      elseif n > k or d > 0 then new[tostring(n + d)] = v end
    end
    vs.panels = next(new) and new or nil
  end
  for _, c in ipairs(children(cfg, name)) do
    local st = c.attach.station
    if st and st >= k then c.attach.station = st + d end
  end
end

-- Inserts panel p ({span=, chord=, ...}) at position k (1 to n + 1; nil: the end).
function M.panel_insert(cfg, name, k, p)
  local s, err = need(cfg, name)
  if not s then return nil, err end
  local n = #s.panels
  k = k or n + 1
  if math.type(k) ~= "integer" or k < 1 or k > n + 1 then return nil, "no place " .. tostring(k) end
  if type(p) ~= "table" then return nil, "not a panel" end
  local new = {}
  for f, v in pairs(p) do
    local ok
    if f == "airfoil" and v == "interpolated" and k == n + 1 then
      return nil, "the tip can't be interpolated: there's no station after it"
    end
    ok, err = panel_value(f, v, false)
    if ok == nil and err then return nil, err end
    new[f] = ok
  end
  if not new.span or not new.chord then return nil, "a panel needs its span and chord" end
  table.insert(s.panels, k, new)
  renumber(cfg, name, k, 1)
  return new
end

-- Removes panel k, and with it station k.
function M.panel_del(cfg, name, k)
  local s, err = need(cfg, name)
  if not s then return nil, err end
  if not s.panels[k] then return nil, "no panel " .. tostring(k) end
  if #s.panels == 1 then return nil, "a surface keeps one panel at least" end
  for _, c in ipairs(children(cfg, name)) do
    local st = c.attach.station
    if st == k then
      return nil, c.name .. " is attached to station " .. k .. " of " .. name
    end
  end
  table.remove(s.panels, k)
  local last = s.panels[#s.panels]
  if last.airfoil == "interpolated" then last.airfoil = nil end
  renumber(cfg, name, k, -1)
  return true
end

-- Sets a panel's field; nil returns it to its default (span and chord have none).
function M.panel_set(cfg, name, k, field, value)
  local s, err = need(cfg, name)
  if not s then return nil, err end
  local p = s.panels[k]
  if not p then return nil, "no panel " .. tostring(k) end
  if value == nil then
    if field == "span" or field == "chord" then return nil, "the " .. field .. " has no default" end
    local known = false
    for _, f in ipairs(M.PANEL_FIELDS) do known = known or f == field end
    if not known then return nil, "a panel has " .. table.concat(M.PANEL_FIELDS, ", ") end
    p[field] = nil
    return true
  end
  local v, why = panel_value(field, value, k == #s.panels)
  if v == nil and why then return nil, why end
  p[field] = v
  return true
end

-- Controls (§5) ---------------------------------------------------------------------------------

local function control_value(field, v)
  if field == "name" then
    if not valid_name(v) then return nil, NAME_RULE end
  elseif field == "eta" or field == "cf" then
    if type(v) ~= "table" or not finite(v[1]) or (v[2] ~= nil and not finite(v[2])) then
      return nil, field .. " is one or two numbers"
    end
    v = {v[1], v[2]}
    if field == "eta" then
      if v[2] == nil then return nil, "eta is two numbers: start and end" end
      if not (0 <= v[1] and v[1] < v[2] and v[2] <= 1) then
        return nil, "eta goes from 0 to 1, the start before the end"
      end
    else
      for i = 1, 2 do
        if v[i] and not (v[i] > 0 and v[i] < 1) then return nil, "cf is above 0 and below 1" end
      end
    end
  elseif field == "gain" then
    if not finite(v) then return nil, "the gain is a number" end
  elseif field == "sign" then
    if v ~= 1 and v ~= -1 then return nil, "the sign is 1 or -1" end
  else
    return nil, "a control has name, eta, cf, gain and sign"
  end
  return v
end

-- Adds control c ({name=, eta=, cf=, gain=, sign=}) to surface `name`; returns its index.
function M.control_add(cfg, name, c)
  local s, err = need(cfg, name)
  if not s then return nil, err end
  if type(c) ~= "table" then return nil, "not a control" end
  local new = {}
  for f, v in pairs(c) do
    local ok, why = control_value(f, v)
    if ok == nil and why then return nil, why end
    new[f] = ok
  end
  if not new.name or not new.eta or not new.cf then return nil, "a control needs a name, eta and cf" end
  for _, o in ipairs(s.controls or {}) do
    if o.name == new.name then return nil, name .. " has a control " .. new.name .. " already" end
  end
  s.controls = s.controls or {}
  s.controls[#s.controls + 1] = new
  return #s.controls
end

function M.control_set(cfg, name, i, field, value)
  local s, err = need(cfg, name)
  if not s then return nil, err end
  local c = s.controls and s.controls[i]
  if not c then return nil, "no control " .. tostring(i) end
  if value == nil then
    if field ~= "gain" and field ~= "sign" then return nil, "the " .. field .. " has no default" end
    c[field] = nil
    return true
  end
  local v, why = control_value(field, value)
  if v == nil and why then return nil, why end
  if field == "name" then
    for j, o in ipairs(s.controls) do
      if j ~= i and o.name == v then return nil, name .. " has a control " .. v .. " already" end
    end
    local old = c.name
    c[field] = v
    if not M.has_control(cfg, old) then M.cases_rename_control(cfg, old, v) end
    return true
  end
  c[field] = v
  return true
end

function M.control_del(cfg, name, i)
  local s, err = need(cfg, name)
  if not s then return nil, err end
  if not (s.controls and s.controls[i]) then return nil, "no control " .. tostring(i) end
  local gone = s.controls[i].name
  table.remove(s.controls, i)
  if #s.controls == 0 then s.controls = nil end
  if not M.has_control(cfg, gone) then M.cases_rename_control(cfg, gone, nil) end
  return true
end

-- Whether any surface has a control of that name (the same name on several is one control).
function M.has_control(cfg, name)
  for _, s in ipairs(cfg.surfaces) do
    for _, c in ipairs(s.controls or {}) do if c.name == name then return true end end
  end
  return false
end

-- The controls' names, in the order AVL numbers them: by surface, then within it.
function M.control_names(cfg)
  local out, seen = {}, {}
  for _, s in ipairs(cfg.surfaces) do
    for _, c in ipairs(s.controls or {}) do
      if not seen[c.name] then seen[c.name] = true out[#out + 1] = c.name end
    end
  end
  return out
end

-- Reference values (§5a) --------------------------------------------------------------------------

-- main: a surface's name, or nil for the default (the first mirrored surface).
function M.set_main(cfg, name)
  if name ~= nil and not M.surface(cfg, name) then return nil, "no surface " .. tostring(name) end
  cfg.main = name
  return true
end

-- One reference value given (a number), or nil to compute it.
function M.set_ref(cfg, field, value)
  local known = false
  for _, f in ipairs(M.REF_FIELDS) do known = known or f == field end
  if not known then return nil, "the reference values are " .. table.concat(M.REF_FIELDS, ", ") end
  if value ~= nil then
    if not finite(value) then return nil, "the value is a number" end
    if (field == "area" or field == "chord" or field == "span") and value <= 0 then
      return nil, "the " .. field .. " is above 0"
    end
  end
  cfg.ref = cfg.ref or {}
  cfg.ref[field] = value
  if not next(cfg.ref) then cfg.ref = nil end
  return true
end

-- The vlm scope (§7) ----------------------------------------------------------------------------

-- A vlm setting: (nil, nil, "cdp" or "ncrit", v) for the configuration; (surface, nil, field, v) with field
-- nc, cspacing or cdcl; (surface, panel, field, v) with field ns or spacing. nil clears it.
function M.vlm_set(cfg, sname, panel, field, value)
  local s
  if sname ~= nil then
    local err
    s, err = need(cfg, sname)
    if not s then return nil, err end
  end
  if value ~= nil then
    if field == "cdp" or field == "nc" or field == "ns" or field == "ncrit" then
      if field == "cdp" then
        if not finite(value) or value < 0 then return nil, "CDp is a number from 0" end
      elseif field == "ncrit" then
        if not finite(value) or value <= 0 or value > 20 then return nil, "Ncrit is above 0, at most 20" end
      elseif math.type(value) ~= "integer" or value < 1 or value > 200 then
        return nil, field .. " is a whole number from 1 to 200"
      end
    elseif field == "cspacing" or field == "spacing" then
      if not M.SPACINGS[value] then return nil, "a spacing is uniform, cosine, sine-root or sine-tip" end
    elseif field == "cdcl" then
      if type(value) ~= "table" or #value ~= 6 then return nil, "CDCL is three pairs: CL, CD" end
      for i = 1, 6 do if not finite(value[i]) then return nil, "CDCL is three pairs: CL, CD" end end
      if not (value[1] < value[3] and value[3] < value[5]) then
        return nil, "CDCL's CLs go up: negative stall, minimum drag, positive stall"
      end
      value = copy(value)
    end
  end
  local where = (field == "cdp" or field == "ncrit") and "c" or (field == "nc" or field == "cspacing" or field == "cdcl") and "s"
    or (field == "ns" or field == "spacing") and "p"
  if not where then return nil, "vlm has cdp, ncrit; per surface nc, cspacing, cdcl; per panel ns, spacing" end
  if (where == "c") ~= (sname == nil) or (where == "p") ~= (panel ~= nil) then
    return nil, field .. (where == "c" and " is the configuration's" or where == "s" and " is a surface's"
      or " is a panel's")
  end
  if panel ~= nil and not s.panels[panel] then return nil, sname .. " has no panel " .. tostring(panel) end
  -- Set, making the tables on the way, then prune the empty ones.
  local v = cfg.vlm or {}
  cfg.vlm = v
  if where == "c" then
    v[field] = value
  else
    v.surfaces = v.surfaces or {}
    local vs = v.surfaces[sname] or {}
    v.surfaces[sname] = vs
    if where == "s" then
      vs[field] = value
    else
      vs.panels = vs.panels or {}
      local key = tostring(panel)
      local vp = vs.panels[key] or {}
      vs.panels[key] = vp
      vp[field] = value
      if not next(vp) then vs.panels[key] = nil end
      if not next(vs.panels) then vs.panels = nil end
    end
    if not next(vs) then v.surfaces[sname] = nil end
    if not next(v.surfaces) then v.surfaces = nil end
  end
  if not next(v) then cfg.vlm = nil end
  return true
end

-- Run cases (Part E, §13) ------------------------------------------------------------------------

M.CASE_FIELDS = {"speed", "mass", "altitude", "rho", "nu", "mach"}
M.VARIABLES = {"alpha", "beta", "p", "q", "r"}          -- and the controls, by name
M.CONSTRAINTS = {"cl", "cy", "rm", "pm", "ym"}          -- and the controls' deflections, by name
local function member(list, v)
  for _, x in ipairs(list) do if x == v then return true end end
  return false
end

function M.case(cfg, name)
  for i, c in ipairs(cfg.cases or {}) do if c.name == name then return c, i end end
end

local function need_case(cfg, name)
  local c, i = M.case(cfg, name)
  if not c then return nil, "no case " .. tostring(name) end
  return c, i
end

-- A new case, empty (everything at its default), at index `at` (default the end).
function M.case_add(cfg, name, at)
  if not valid_name(name) then return nil, NAME_RULE end
  if M.case(cfg, name) then return nil, "case " .. name .. " exists already" end
  cfg.cases = cfg.cases or {}
  local c = {name = name}
  table.insert(cfg.cases, at or #cfg.cases + 1, c)
  return c
end

function M.case_del(cfg, name)
  local c, i = need_case(cfg, name)
  if not c then return nil, i end
  table.remove(cfg.cases, i)
  if #cfg.cases == 0 then cfg.cases = nil end
  return true
end

function M.case_rename(cfg, old, new)
  local c, err = need_case(cfg, old)
  if not c then return nil, err end
  if old == new then return true end
  if not valid_name(new) then return nil, NAME_RULE end
  if M.case(cfg, new) then return nil, "case " .. new .. " exists already" end
  c.name = new
  return true
end

-- A case's flight condition: speed (m/s), mass (kg), altitude (m), rho (kg/m³), nu (m²/s), mach;
-- nil clears it.
function M.case_set(cfg, name, field, value)
  local c, err = need_case(cfg, name)
  if not c then return nil, err end
  if not member(M.CASE_FIELDS, field) then
    return nil, "a case has " .. table.concat(M.CASE_FIELDS, ", ") .. ", cg, set and sweep"
  end
  if value ~= nil then
    if not finite(value) then return nil, field .. " is a number" end
    if field == "altitude" then
      if value < -500 or value > 11000 then return nil, "the altitude is from -500 to 11000 m" end
    elseif field == "mach" then
      if value < 0 or value >= 1 then return nil, "Mach is from 0 to below 1" end
    elseif value <= 0 then
      return nil, field .. " is above 0"
    end
  end
  c[field] = value
  return true
end

-- One coordinate of a case's CG (x, y or z); nil returns it to §5a's.
function M.case_cg(cfg, name, axis, value)
  local c, err = need_case(cfg, name)
  if not c then return nil, err end
  if axis ~= "x" and axis ~= "y" and axis ~= "z" then return nil, "the CG is x, y, z" end
  if value ~= nil and not finite(value) then return nil, "the CG is x, y, z, numbers" end
  c.cg = c.cg or {}
  c.cg[axis] = value
  if not next(c.cg) then c.cg = nil end
  return true
end

local function is_variable(cfg, v) return member(M.VARIABLES, v) or M.has_control(cfg, v) end
local function is_constraint(cfg, v) return member(M.CONSTRAINTS, v) or M.has_control(cfg, v) end

-- What sets a variable: hold(cfg, case, var, 5) holds it at 5; hold(..., var, "cl", 0.4) sets it
-- by a constraint; hold(..., var, nil) back to 0. A constraint sets one variable at most.
function M.case_hold(cfg, name, var, a, b)
  local c, err = need_case(cfg, name)
  if not c then return nil, err end
  if not is_variable(cfg, var) then
    return nil, "a variable is alpha, beta, p, q, r or a control: " .. tostring(var)
  end
  local value
  if type(a) == "number" and b == nil then
    if not finite(a) then return nil, "the value is a number" end
    value = a
  elseif type(a) == "string" then
    if not is_constraint(cfg, a) then
      return nil, "a constraint is cl, cy, rm, pm, ym or a control: " .. a
    end
    if not finite(b) then return nil, "the constraint's value is a number" end
    for v, h in pairs(c.set or {}) do
      if v ~= var and type(h) == "table" and next(h) == a then
        return nil, a .. " already sets " .. v
      end
    end
    value = {[a] = b}
  elseif a ~= nil then
    return nil, "a value, or a constraint and its value"
  end
  c.set = c.set or {}
  c.set[var] = value
  if not next(c.set) then c.set = nil end
  return true
end

-- The variable a constraint sets in a case, if any.
function M.case_constrained(c, con)
  for v, h in pairs(c.set or {}) do
    if type(h) == "table" and next(h) == con then return v end
  end
end

-- A case's sweep: (key, {start, end, step}), key a variable (its value, or its constraint's) or a
-- constraint (the value of the variable it sets); nil for none. One sweep a case.
function M.case_sweep(cfg, name, key, range)
  local c, err = need_case(cfg, name)
  if not c then return nil, err end
  if key == nil then c.sweep = nil return true end
  if not is_variable(cfg, key) and not is_constraint(cfg, key) then
    return nil, "a sweep is of a variable or a constraint: " .. tostring(key)
  end
  if type(range) ~= "table" or not (finite(range[1]) and finite(range[2]) and finite(range[3])) then
    return nil, "a sweep is start, end, step"
  end
  local a, e, d = range[1], range[2], range[3]
  if d == 0 or (e - a) * d < 0 then return nil, "the step goes from the start towards the end" end
  if math.abs(e - a) / math.abs(d) > 200 then return nil, "a sweep has 200 points at most" end
  c.sweep = {[key] = {a, e, d}}
  return true
end

-- The points of a sweep: start, start + step, ..., the end when the steps reach it.
function M.sweep_points(range)
  local a, e, d = range[1], range[2], range[3]
  local n = math.floor((e - a) / d + 1e-9)
  local out = {}
  for i = 0, n do out[#out + 1] = a + i * d end
  return out
end

-- A control renamed (to new) or gone (new nil): the cases follow.
function M.cases_rename_control(cfg, old, new)
  for _, c in ipairs(cfg.cases or {}) do
    if c.set then
      local set = {}
      for v, h in pairs(c.set) do
        local nv = v
        if v == old then nv = new end
        if type(h) == "table" and next(h) == old then
          h = new and {[new] = h[old]} or nil
        end
        if nv and h ~= nil then set[nv] = h end
      end
      c.set = next(set) and set or nil
    end
    if c.sweep and next(c.sweep) == old then
      c.sweep = new and {[new] = c.sweep[old]} or nil
    end
  end
end

-- A file's table -----------------------------------------------------------------------------------

local SURFACE_KEYS = {name = 1, mirror = 1, inverted = 1, at = 1, attach = 1, root = 1, panels = 1,
                      controls = 1}
local TOP_KEYS = {format = 1, name = 1, main = 1, ref = 1, surfaces = 1, vlm = 1, cases = 1}

local function unknown(t, keys, where)
  for k in pairs(t) do
    if not keys[k] then return where .. ": " .. tostring(k) .. " is not known" end
  end
end

-- A list read from JSON: sos.json writes an empty list as {}, which reads back as an empty table.
local function list(v)
  return type(v) == "table" and v or nil
end

local function adopt_cases(cfg, cases)
  if type(cases) ~= "table" then return nil, "cases is a list" end
  for i, t in ipairs(cases) do
    local where = "case " .. i
    if type(t) ~= "table" then return nil, where .. " is not a case" end
    local c, err = M.case_add(cfg, t.name)
    if not c then return nil, where .. ": " .. err end
    where = "case " .. c.name
    local bad = unknown(t, {name = 1, speed = 1, mass = 1, altitude = 1, rho = 1, nu = 1, mach = 1,
                            cg = 1, set = 1, sweep = 1}, where)
    if bad then return nil, bad end
    local ok
    for _, f in ipairs(M.CASE_FIELDS) do
      if t[f] ~= nil then
        ok, err = M.case_set(cfg, c.name, f, t[f])
        if not ok then return nil, where .. ": " .. err end
      end
    end
    if t.cg ~= nil then
      if type(t.cg) ~= "table" then return nil, where .. ": the CG is x, y, z" end
      bad = unknown(t.cg, {x = 1, y = 1, z = 1}, where .. ", cg")
      if bad then return nil, bad end
      for _, a in ipairs({"x", "y", "z"}) do
        if t.cg[a] ~= nil then
          ok, err = M.case_cg(cfg, c.name, a, t.cg[a])
          if not ok then return nil, where .. ": " .. err end
        end
      end
    end
    if t.set ~= nil then
      if type(t.set) ~= "table" then return nil, where .. ": set is variables" end
      local names = {}
      for v in pairs(t.set) do names[#names + 1] = v end
      table.sort(names)
      for _, v in ipairs(names) do
        local h = t.set[v]
        if type(h) == "table" then
          local con, val = next(h)
          if con == nil or next(h, con) ~= nil then
            return nil, where .. ", " .. tostring(v) .. ": one constraint and its value"
          end
          ok, err = M.case_hold(cfg, c.name, v, con, val)
        else
          ok, err = M.case_hold(cfg, c.name, v, h)
        end
        if not ok then return nil, where .. ": " .. err end
      end
    end
    if t.sweep ~= nil then
      if type(t.sweep) ~= "table" then return nil, where .. ": one sweep" end
      local key, range = next(t.sweep)
      if key == nil or next(t.sweep, key) ~= nil then return nil, where .. ": one sweep" end
      ok, err = M.case_sweep(cfg, c.name, key, range)
      if not ok then return nil, where .. ": " .. err end
    end
  end
  return true
end

-- Takes a table read from a file and returns it as a configuration, or nil and what is wrong
-- with it. Keys another program owns (its scope, Part B) are kept as they are.
function M.adopt(t)
  if type(t) ~= "table" then return nil, "not a configuration" end
  if t.format ~= M.FORMAT then
    return nil, "format " .. tostring(t.format) .. " is not known (geom reads format 2)"
  end
  local cfg, err = M.new(t.name)
  if not cfg then return nil, "name: " .. err end
  local surfaces = list(t.surfaces)
  if not surfaces or #surfaces == 0 then return nil, "no surfaces" end
  for i, st in ipairs(surfaces) do
    local where = "surface " .. i
    if type(st) ~= "table" then return nil, where .. " is not a surface" end
    local s
    s, err = M.surface_add(cfg, st.name)
    if not s then return nil, where .. ": " .. err end
    where = "surface " .. s.name
    local bad = unknown(st, SURFACE_KEYS, where)
    if bad then return nil, bad end
    local ok = true
    for _, f in ipairs({"mirror", "inverted"}) do
      if st[f] ~= nil then
        ok, err = M.set_flag(cfg, s.name, f, st[f])
        if not ok then return nil, where .. ", " .. f .. ": " .. err end
      end
    end
    local panels = list(st.panels)
    if not panels or #panels == 0 then return nil, where .. ": no panels" end
    for k, p in ipairs(panels) do
      if type(p) ~= "table" then return nil, where .. ", panel " .. k .. " is not a panel" end
      ok, err = M.panel_insert(cfg, s.name, k, p)
      if not ok then return nil, where .. ", panel " .. k .. ": " .. err end
    end
    if panels[#panels].airfoil == "interpolated" then
      return nil, where .. ": the tip can't be interpolated"
    end
    if (st.at == nil) == (st.attach == nil) then return nil, where .. ": give at or attach, one of them" end
    if st.at ~= nil then
      local a = type(st.at) == "table" and st.at or {}
      bad = unknown(a, {x = 1, y = 1, z = 1}, where .. ", at")
      if bad then return nil, bad end
      ok, err = M.set_at(cfg, s.name, a.x, a.y, a.z)
    else
      local a = type(st.attach) == "table" and st.attach or {}
      bad = unknown(a, {to = 1, station = 1, align = 1, offset = 1}, where .. ", attach")
      if bad then return nil, bad end
      ok, err = M.set_attach(cfg, s.name, a.to, a.station, a.align, a.offset)
    end
    if not ok then return nil, where .. ": " .. err end
    if st.root ~= nil then
      if type(st.root) ~= "table" then return nil, where .. ": root is chord, twist, airfoil" end
      bad = unknown(st.root, {chord = 1, twist = 1, airfoil = 1}, where .. ", root")
      if bad then return nil, bad end
      for _, f in ipairs({"chord", "twist", "airfoil"}) do
        if st.root[f] ~= nil then
          ok, err = M.set_root(cfg, s.name, f, st.root[f])
          if not ok then return nil, where .. ", root: " .. err end
        end
      end
    end
    for j, c in ipairs(list(st.controls) or {}) do
      bad = type(c) == "table" and unknown(c, {name = 1, eta = 1, cf = 1, gain = 1, sign = 1},
        where .. ", control " .. j)
      if bad then return nil, bad end
      ok, err = M.control_add(cfg, s.name, c)
      if not ok then return nil, where .. ", control " .. j .. ": " .. err end
    end
  end
  for k, v in pairs(t) do                 -- other programs' scopes, kept as they are
    if not TOP_KEYS[k] then cfg[k] = copy(v) end
  end
  if t.main ~= nil then
    local ok
    ok, err = M.set_main(cfg, t.main)
    if not ok then return nil, "main: " .. err end
  end
  if t.ref ~= nil then
    if type(t.ref) ~= "table" then return nil, "ref is area, chord, span, x, y, z" end
    for k, v in pairs(t.ref) do
      local ok
      ok, err = M.set_ref(cfg, k, v)
      if not ok then return nil, "ref: " .. err end
    end
  end
  if t.cases ~= nil then
    local ok
    ok, err = adopt_cases(cfg, t.cases)
    if not ok then return nil, err end
  end
  if t.vlm ~= nil then
    local v = t.vlm
    if type(v) ~= "table" then return nil, "vlm is not a scope" end
    local bad = unknown(v, {cdp = 1, ncrit = 1, surfaces = 1}, "vlm")
    if bad then return nil, bad end
    local ok
    for _, f in ipairs({"cdp", "ncrit"}) do
      if v[f] ~= nil then
        ok, err = M.vlm_set(cfg, nil, nil, f, v[f])
        if not ok then return nil, "vlm: " .. err end
      end
    end
    for sname, vs in pairs(type(v.surfaces) == "table" and v.surfaces or {}) do
      local where = "vlm, surface " .. tostring(sname)
      if not M.surface(cfg, sname) then return nil, where .. ": no such surface" end
      if type(vs) ~= "table" then return nil, where .. ": not settings" end
      bad = unknown(vs, {nc = 1, cspacing = 1, cdcl = 1, panels = 1}, where)
      if bad then return nil, bad end
      for _, f in ipairs({"nc", "cspacing", "cdcl"}) do
        if vs[f] ~= nil then
          ok, err = M.vlm_set(cfg, sname, nil, f, vs[f])
          if not ok then return nil, where .. ": " .. err end
        end
      end
      for key, vp in pairs(type(vs.panels) == "table" and vs.panels or {}) do
        local n = math.tointeger(tonumber(key))
        local pw = where .. ", panel " .. tostring(key)
        if not n or tostring(n) ~= tostring(key) then return nil, pw .. ": not a panel number" end
        if type(vp) ~= "table" then return nil, pw .. ": not settings" end
        bad = unknown(vp, {ns = 1, spacing = 1}, pw)
        if bad then return nil, bad end
        for f, val in pairs(vp) do
          ok, err = M.vlm_set(cfg, sname, n, f, val)
          if not ok then return nil, pw .. ": " .. err end
        end
      end
    end
  end
  return cfg
end

return M
