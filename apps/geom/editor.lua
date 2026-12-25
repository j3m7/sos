-- geom's editor (geom/DESIGN.md §12a): full-screen, the inputs in grids you move through with
-- the keys, the derived figures beside and below them, recomputed after each change.
--   require("editor")(scr, cfg, path [, known]) runs it on an open screen until quit.
-- known(name), if given, says whether the airfoil database has an airfoil (§3a's warning).
local tui = require("tui")
local config = require("config")
local shape = require("shape")
local store = require("store")

local UNDO = 30                         -- changes kept for undo

local function f3(v) return ("%.3f"):format(v) end
local function f2(v) return ("%.2f"):format(v) end
local function f1(v) return ("%.1f"):format(v) end
local function full(v) return ("%.10g"):format(v) end
local function trim(t) return (t:gsub("^%s+", ""):gsub("%s+$", "")) end

local function number(text)
  local v = tonumber(trim(text))
  if not v then return nil, "'" .. trim(text) .. "' isn't a number" end
  return v
end

local function yesno(text)
  local t = trim(text):lower()
  if t == "yes" or t == "y" or t == "on" or t == "1" then return true end
  if t == "no" or t == "n" or t == "off" or t == "0" then return false end
  return nil, "yes or no"
end

return function(scr, cfg, path, known)
  local E = {cfg = cfg, path = path, modified = false, undo = {}, mode = "geom"}
  local D = {}                          -- what the configuration gives, after each change
  local list                            -- the surfaces' list; its selection is the surface shown
  local app

  local function surf() return E.cfg.surfaces[list and list.sel or 1] end

  local function derive()
    local c = E.cfg
    D.S = shape.stations(c)
    D.ref, D.referr = shape.ref(c, D.S)
    D.checks = shape.checks(c, D.S, known)
    D.vlm, D.vlmerr = shape.vlm(c, D.S)
  end

  -- A change through config: kept for undo if it is accepted, dropped if not.
  local function change(fn)
    local before = config.copy(E.cfg)
    local ok, why = fn(E.cfg)
    if not ok then
      E.cfg = before
      return nil, why
    end
    table.insert(E.undo, before)
    if #E.undo > UNDO then table.remove(E.undo, 1) end
    E.modified = true
    derive()
    return true
  end

  local function stations(s) return D.S[s.name] end

  -- --- the surface: placing it (§2) and its flags ---------------------------------------------------
  local place_cols = {
    {title = "place", width = 8, key = "place"},
    {title = "stn", width = 4, align = "r", key = "station"},
    {title = "align", width = 5, key = "align", choices = {"le", "qc", "te"}},
    {title = "x", width = 7, align = "r", key = "x"},
    {title = "y", width = 7, align = "r", key = "y"},
    {title = "z", width = 7, align = "r", key = "z"},
    {title = "mirror", width = 6, key = "mirror", choices = {"yes", "no"}},
    {title = "inverted", width = 8, key = "inverted", choices = {"no", "yes"}},
  }

  local function place_value(s, key)
    if key == "place" then return s.attach and s.attach.to or "fixed" end
    if key == "mirror" or key == "inverted" then
      local on = key == "mirror" and config.mirrored(s) or key == "inverted" and config.inverted(s)
      return on and "yes" or "no", s[key] == nil and "dim"
    end
    if s.attach then
      local a = s.attach
      if key == "station" then
        if a.station then return tostring(a.station) end
        return "tip", "dim"
      elseif key == "align" then return a.align or "qc", not a.align and "dim" or nil end
      local o = a.offset and a.offset[key]
      if o then return f3(o) end
      return f3(0), "dim"
    end
    if key == "station" or key == "align" then return "" end
    return f3(s.at[key])
  end

  -- Fixing an attached surface where it is: its inherited root values become its own.
  local function fix(c, s)
    local r = stations(s)
    if r.err then return nil, "it can't be placed: " .. r.err end
    local p0 = r.st[0]
    local inh = p0.inherits or {}
    if inh.chord and not config.set_root(c, s.name, "chord", p0.c) then return nil, "no chord" end
    if inh.twist then config.set_root(c, s.name, "twist", p0.theta) end
    if inh.airfoil and p0.af and #p0.af == 1 then config.set_root(c, s.name, "airfoil", p0.af[1][1]) end
    return config.set_at(c, s.name, p0.x, p0.y, p0.z)
  end

  local function place_edit(_, col, text)
    local s, key = surf(), col.key
    if key == "mirror" or key == "inverted" then
      local on, why = yesno(text)
      if on == nil then return nil, why end
      return change(function(c) return config.set_flag(c, s.name, key, on) end)
    end
    if key == "place" then
      local to = trim(text)
      if to == "" or to == "fixed" then
        if not s.attach then return true end
        return change(function(c) return fix(c, s) end)
      end
      if s.attach and s.attach.to == to then return true end
      return change(function(c) return config.set_attach(c, s.name, to) end)
    end
    if s.attach then
      local a = s.attach
      local st, al, off = a.station, a.align, config.copy(a.offset)
      if key == "station" then
        local t = trim(text)
        if t == "tip" or t == "" then st = nil
        else
          st = math.tointeger(tonumber(t))
          if not st then return nil, "a station is a whole number, 0 the root" end
        end
      elseif key == "align" then al = trim(text):lower()
      else
        local v, why = number(text)
        if not v then return nil, why end
        off = off or {}
        off[key] = v
      end
      return change(function(c) return config.set_attach(c, s.name, a.to, st, al, off) end)
    end
    if key == "station" or key == "align" then return nil, "a fixed surface has no " .. key end
    local v, why = number(text)
    if not v then return nil, why end
    local at = {x = s.at.x, y = s.at.y, z = s.at.z}
    at[key] = v
    return change(function(c) return config.set_at(c, s.name, at.x, at.y, at.z) end)
  end

  local function place_clear(_, col)
    local s, key = surf(), col.key
    if key == "mirror" or key == "inverted" then
      return change(function(c) return config.set_flag(c, s.name, key, nil) end)
    end
    if not s.attach then return nil, "a fixed surface's " .. key .. " has no default" end
    local a = s.attach
    local st, al, off = a.station, a.align, config.copy(a.offset)
    if key == "station" then st = nil
    elseif key == "align" then al = nil
    elseif key == "place" then return nil, "type fixed, or the name of the surface it is attached to"
    else
      if off then off[key] = nil end
      if off and not next(off) then off = nil end
    end
    return change(function(c) return config.set_attach(c, s.name, a.to, st, al, off) end)
  end

  local place = tui.grid{
    columns = place_cols, count = function() return surf() and 1 or 0 end, spill = true,
    cell = function(_, col) return place_value(surf(), col.key) end,
    value = function(_, col)
      local s = surf()
      if s.at and s.at[col.key] then return full(s.at[col.key]) end
      local o = s.attach and s.attach.offset and s.attach.offset[col.key]
      return o and full(o)
    end,
    edit = place_edit, clear = place_clear,
  }

  -- --- the root: chord, twist, airfoil (§2, §3a) ------------------------------------------------------
  local root = tui.grid{
    columns = {
      {title = "", width = 4, edit = false, key = "label"},
      {title = "chord", width = 7, align = "r", key = "chord"},
      {title = "twist", width = 6, align = "r", key = "twist"},
      {title = "airfoil", width = 18, key = "airfoil"},
    },
    count = function() return surf() and 1 or 0 end, spill = true,
    cell = function(_, col)
      local s = surf()
      if col.key == "label" then return "root" end
      local given = s.root and s.root[col.key]
      local r = stations(s)
      local p0 = not r.err and r.st[0]
      if col.key == "airfoil" then
        if given then return given end
        if p0 and p0.af then return shape.airfoil_text(p0.af), "dim" end
        return "missing", "red"
      end
      local fmt = col.key == "chord" and f3 or f2
      if given then return fmt(given) end
      if p0 then return fmt(col.key == "chord" and p0.c or p0.theta), "dim" end
      return col.key == "chord" and "?" or f2(0), col.key == "chord" and "red" or "dim"
    end,
    value = function(_, col)
      local v = surf().root and surf().root[col.key]
      return type(v) == "number" and full(v) or v
    end,
    edit = function(_, col, text)
      local s, v = surf(), trim(text)
      if col.key ~= "airfoil" then
        local why
        v, why = number(text)
        if not v then return nil, why end
      elseif v == "" then v = nil end
      return change(function(c) return config.set_root(c, s.name, col.key, v) end)
    end,
    clear = function(_, col)
      local s = surf()
      return change(function(c) return config.set_root(c, s.name, col.key, nil) end)
    end,
  }

  -- --- the panels (§3) and the stations they give ------------------------------------------------------
  local panel_cols = {
    {title = "#", width = 2, align = "r", edit = false, key = "n"},
    {title = "span", width = 6, align = "r", key = "span", fmt = f3},
    {title = "sweep", width = 5, align = "r", key = "sweep", fmt = f1},
    {title = "dihed", width = 5, align = "r", key = "dihedral", fmt = f1},
    {title = "twist", width = 6, align = "r", key = "twist", fmt = f2},
    {title = "chord", width = 6, align = "r", key = "chord", fmt = f3},
    {title = "airfoil", width = 8, key = "airfoil"},
    {title = "\u{2502}   x", width = 7, align = "r", edit = false, key = "x"},
    {title = "y", width = 6, align = "r", edit = false, key = "y"},
    {title = "z", width = 6, align = "r", edit = false, key = "z"},
    {title = "Xle", width = 6, align = "r", edit = false, key = "xle"},
    {title = "s", width = 6, align = "r", edit = false, key = "s"},
  }

  local panels = tui.grid{
    columns = panel_cols, spill = true,
    count = function() return surf() and #surf().panels or 0 end,
    cell = function(k, col)
      local s = surf()
      local p, key = s.panels[k], col.key
      if key == "n" then return tostring(k) end
      if col.edit == false then
        local r = stations(s)
        if r.err then return "" end
        local st = r.st[k]
        local v = key == "xle" and st.x - st.c / 4 or st[key]
        return (key == "x" and "\u{2502}" or "") .. f3(v), "cyan"
      end
      if key == "airfoil" then
        if p.airfoil == "interpolated" then return "interp" end
        if p.airfoil then return p.airfoil end
        local r = stations(s)
        local af = not r.err and r.st[k].af
        return af and shape.airfoil_text(af) or "missing", "dim"
      end
      if p[key] then return col.fmt(p[key]) end
      return col.fmt(0), "dim"
    end,
    value = function(k, col)
      local v = surf().panels[k][col.key]
      return type(v) == "number" and full(v) or v
    end,
    edit = function(k, col, text)
      local s, v = surf(), trim(text)
      if col.key == "airfoil" then
        if v == "" or v == "previous" then v = nil
        elseif v == "interp" or v == "i" then v = "interpolated" end
      else
        local why
        v, why = number(text)
        if not v then return nil, why end
      end
      return change(function(c) return config.panel_set(c, s.name, k, col.key, v) end)
    end,
    clear = function(k, col)
      local s = surf()
      return change(function(c) return config.panel_set(c, s.name, k, col.key, nil) end)
    end,
  }

  -- --- the controls (§5) ---------------------------------------------------------------------------
  local ctl_cols = {
    {title = "control", width = 8, key = "name"},
    {title = "\u{3b7}1", width = 5, align = "r", key = "eta", i = 1},
    {title = "\u{3b7}2", width = 5, align = "r", key = "eta", i = 2},
    {title = "cf1", width = 5, align = "r", key = "cf", i = 1},
    {title = "cf2", width = 5, align = "r", key = "cf", i = 2},
    {title = "gain", width = 5, align = "r", key = "gain"},
    {title = "sign", width = 4, align = "r", key = "sign", choices = {"+1", "-1"}},
  }

  local controls = tui.grid{
    columns = ctl_cols, spill = true,
    count = function() local s = surf() return s and s.controls and #s.controls or 0 end,
    cell = function(i, col)
      local c = surf().controls[i]
      local v = c[col.key]
      if col.key == "name" then return v end
      if col.i then
        if col.key == "cf" and col.i == 2 and v[2] == nil then return f2(v[1]), "dim" end
        return f2(v[col.i])
      end
      if col.key == "gain" then return v and f2(v) or f2(1), v == nil and "dim" or nil end
      return (v or 1) > 0 and "+1" or "-1", v == nil and "dim" or nil
    end,
    value = function(i, col)
      local v = surf().controls[i][col.key]
      if col.i then v = v[col.i] end
      return type(v) == "number" and full(v) or v
    end,
    edit = function(i, col, text)
      local s = surf()
      local c = s.controls[i]
      local v = trim(text)
      if col.key ~= "name" then
        local why
        v, why = number(text)
        if not v then return nil, why end
      end
      if col.i then
        local pair = {c[col.key][1], c[col.key][2]}
        pair[col.i] = v
        v = pair
      end
      return change(function(cf) return config.control_set(cf, s.name, i, col.key, v) end)
    end,
    clear = function(i, col)
      local s = surf()
      local c = s.controls[i]
      if col.key == "cf" and col.i == 2 then
        return change(function(cf) return config.control_set(cf, s.name, i, "cf", {c.cf[1]}) end)
      end
      return change(function(cf) return config.control_set(cf, s.name, i, col.key, nil) end)
    end,
  }

  -- --- the reference values (§5a) --------------------------------------------------------------------
  local ref_cols = {
    {width = 8, edit = false, key = "label", text = "ref from"},
    {width = 8, key = "main"},
    {width = 2, edit = false, key = "label", text = " S"},
    {width = 6, align = "r", key = "area"},
    {width = 1, edit = false, key = "label", text = "c"},
    {width = 6, align = "r", key = "chord"},
    {width = 1, edit = false, key = "label", text = "b"},
    {width = 6, align = "r", key = "span"},
    {width = 10, edit = false, key = "label", text = " moment pt"},
    {width = 6, align = "r", key = "x"},
    {width = 6, align = "r", key = "y"},
    {width = 6, align = "r", key = "z"},
  }

  local ref = tui.grid{
    columns = ref_cols, header = false, count = 1, spill = true,
    cell = function(_, col)
      if col.key == "label" then return col.text, "dim" end
      if col.key == "main" then
        if E.cfg.main then return E.cfg.main end
        return D.ref.main or "none", "dim"
      end
      local v = D.ref[col.key]
      if v == nil then return "?", "red" end
      return f3(v), not D.ref.given[col.key] and "dim" or nil
    end,
    value = function(_, col)
      if col.key == "main" then return E.cfg.main end
      local v = E.cfg.ref and E.cfg.ref[col.key]
      return v and full(v)
    end,
    edit = function(_, col, text)
      if col.key == "main" then
        local name = trim(text)
        return change(function(c) return config.set_main(c, name ~= "" and name or nil) end)
      end
      local v, why = number(text)
      if not v then return nil, why end
      return change(function(c) return config.set_ref(c, col.key, v) end)
    end,
    clear = function(_, col)
      if col.key == "main" then return change(function(c) return config.set_main(c, nil) end) end
      return change(function(c) return config.set_ref(c, col.key, nil) end)
    end,
  }

  -- --- the vlm scope's screen (§7, §10) -----------------------------------------------------------
  local SPACINGS = {"uniform", "cosine", "sine-root", "sine-tip"}
  local function vlmscope(s)
    local v = E.cfg.vlm and E.cfg.vlm.surfaces and E.cfg.vlm.surfaces[s.name]
    return v or {}
  end

  local vsurf = tui.grid{
    columns = {
      {title = "nc", width = 4, align = "r", key = "nc"},
      {title = "spacing", width = 9, key = "cspacing", choices = SPACINGS},
      {title = "CDCL: CL1", width = 9, align = "r", key = "cdcl", i = 1},
      {title = "CD1", width = 6, align = "r", key = "cdcl", i = 2},
      {title = "CL2", width = 6, align = "r", key = "cdcl", i = 3},
      {title = "CD2", width = 6, align = "r", key = "cdcl", i = 4},
      {title = "CL3", width = 6, align = "r", key = "cdcl", i = 5},
      {title = "CD3", width = 6, align = "r", key = "cdcl", i = 6},
    },
    count = function() return surf() and 1 or 0 end, spill = true,
    cell = function(_, col)
      local v = vlmscope(surf())
      if col.key == "nc" then return tostring(v.nc or shape.NC), not v.nc and "dim" or nil end
      if col.key == "cspacing" then return v.cspacing or "cosine", not v.cspacing and "dim" or nil end
      if not v.cdcl then return col.i == 1 and "airfoils" or "", "dim" end
      return (col.i % 2 == 1 and f2 or function(x) return ("%.4f"):format(x) end)(v.cdcl[col.i])
    end,
    value = function(_, col)
      local v = vlmscope(surf())[col.key]
      if col.i then v = v and v[col.i] end
      return type(v) == "number" and full(v) or v
    end,
    edit = function(_, col, text)
      local s = surf()
      local v = trim(text)
      if col.key == "nc" then v = math.tointeger(tonumber(v)) or v
      elseif col.i then
        local x, why = number(text)
        if not x then return nil, why end
        local old = vlmscope(s).cdcl
        v = old and {table.unpack(old)} or {-0.5, 0.02, 0.3, 0.01, 1.2, 0.03}
        v[col.i] = x
      end
      return change(function(c) return config.vlm_set(c, s.name, nil, col.key, v) end)
    end,
    clear = function(_, col)
      local s = surf()
      return change(function(c) return config.vlm_set(c, s.name, nil, col.key, nil) end)
    end,
  }

  local vpanels = tui.grid{
    columns = {
      {title = "#", width = 2, align = "r", edit = false, key = "n"},
      {title = "span", width = 6, align = "r", edit = false, key = "span"},
      {title = "ns", width = 4, align = "r", key = "ns"},
      {title = "spacing", width = 9, key = "spacing", choices = SPACINGS},
      {title = "strips", width = 6, align = "r", edit = false, key = "strips"},
    },
    count = function() return surf() and #surf().panels or 0 end, spill = true,
    cell = function(k, col)
      local s = surf()
      if col.key == "n" then return tostring(k) end
      if col.key == "span" then return f3(s.panels[k].span), "dim" end
      if col.key == "ns" then
        local n, given = shape.ns(E.cfg, s.name, k, s.panels[k].span)
        return tostring(n), not given and "dim" or nil
      end
      if col.key == "strips" then
        local v = D.vlm and D.vlm.surfaces[s.name]
        return v and tostring(v.strips[k]) or "", "cyan"
      end
      local p = vlmscope(s).panels
      p = p and p[tostring(k)]
      return p and p.spacing or "cosine", not (p and p.spacing) and "dim" or nil
    end,
    edit = function(k, col, text)
      local s = surf()
      local v = trim(text)
      if col.key == "ns" then v = math.tointeger(tonumber(v)) or v end
      return change(function(c) return config.vlm_set(c, s.name, k, col.key, v) end)
    end,
    clear = function(k, col)
      local s = surf()
      return change(function(c) return config.vlm_set(c, s.name, k, col.key, nil) end)
    end,
  }

  local vconf = tui.grid{
    columns = {{title = "CDp", width = 7, align = "r", key = "cdp"}},
    count = 1, spill = true,
    cell = function()
      local v = E.cfg.vlm and E.cfg.vlm.cdp
      return ("%.4f"):format(v or 0), v == nil and "dim" or nil
    end,
    value = function() local v = E.cfg.vlm and E.cfg.vlm.cdp return v and full(v) end,
    edit = function(_, _, text)
      local v, why = number(text)
      if not v then return nil, why end
      return change(function(c) return config.vlm_set(c, nil, nil, "cdp", v) end)
    end,
    clear = function() return change(function(c) return config.vlm_set(c, nil, nil, "cdp", nil) end) end,
  }

  -- --- the run cases' screen (Part E, §13) ------------------------------------------------------------
  local caselist
  local function case() local l = E.cfg.cases or {} return l[caselist and caselist.sel or 1] end
  local function case_change(fn)
    local c = case()
    if not c then return nil, "no case: a adds one in the list" end
    return change(function(cf) return fn(cf, c.name) end)
  end
  local function g4(v) return ("%.4g"):format(v) end

  local cond_cols = {
    {title = "speed", width = 7, align = "r", key = "speed"},
    {title = "mass", width = 6, align = "r", key = "mass"},
    {title = "alt", width = 6, align = "r", key = "altitude"},
    {title = "rho", width = 7, align = "r", key = "rho"},
    {title = "nu", width = 9, align = "r", key = "nu"},
    {title = "Mach", width = 6, align = "r", key = "mach"},
  }
  local cond = tui.grid{
    columns = cond_cols, count = function() return case() and 1 or 0 end, spill = true,
    cell = function(_, col)
      local c = case()
      local v = c[col.key]
      local rho, nu, a = shape.air(c)
      if col.key == "speed" then
        if v then return f2(v) end
        local V = shape.speed(c, D.ref.area)
        if V then return f2(V), "cyan" end
        return c.mass and "from CL" or "-", "dim"
      elseif col.key == "mass" then return v and f3(v) or "-", not v and "dim" or nil
      elseif col.key == "altitude" then return v and ("%.0f"):format(v) or "0", not v and "dim" or nil
      elseif col.key == "rho" then return ("%.4f"):format(v or rho), not v and "dim" or nil
      elseif col.key == "nu" then return ("%.3e"):format(v or nu), not v and "dim" or nil end
      if v then return ("%.3f"):format(v) end
      local V = shape.speed(c, D.ref.area)
      return V and ("%.3f"):format(V / a) or "0", "dim"
    end,
    value = function(_, col) local v = case()[col.key] return v and full(v) end,
    edit = function(_, col, text)
      local v, why = number(text)
      if not v then return nil, why end
      return case_change(function(cf, n) return config.case_set(cf, n, col.key, v) end)
    end,
    clear = function(_, col)
      return case_change(function(cf, n) return config.case_set(cf, n, col.key, nil) end)
    end,
  }

  local cg = tui.grid{
    columns = {
      {title = "", width = 4, edit = false, key = "label"},
      {title = "x", width = 7, align = "r", key = "x"},
      {title = "y", width = 7, align = "r", key = "y"},
      {title = "z", width = 7, align = "r", key = "z"},
    },
    count = function() return case() and 1 or 0 end, spill = true,
    cell = function(_, col)
      if col.key == "label" then return "CG" end
      local v = case().cg and case().cg[col.key]
      if v then return f3(v) end
      local r = D.ref[col.key]
      return r and f3(r) or "?", "dim"
    end,
    value = function(_, col) local v = case().cg and case().cg[col.key] return v and full(v) end,
    edit = function(_, col, text)
      local v, why = number(text)
      if not v then return nil, why end
      return case_change(function(cf, n) return config.case_cg(cf, n, col.key, v) end)
    end,
    clear = function(_, col)
      return case_change(function(cf, n) return config.case_cg(cf, n, col.key, nil) end)
    end,
  }

  -- the variables, each held at a value or set by a constraint
  local function variables()
    local out = {table.unpack(config.VARIABLES)}
    for _, n in ipairs(config.control_names(E.cfg)) do out[#out + 1] = n end
    return out
  end
  local VARTEXT = {alpha = "alpha (deg)", beta = "beta (deg)", p = "p  pb/2V", q = "q  qc/2V", r = "r  rb/2V"}
  local set = tui.grid{
    columns = {
      {title = "variable", width = 14, edit = false, key = "var"},
      {title = "set by", width = 8, key = "by"},
      {title = "value", width = 8, align = "r", key = "value"},
    },
    count = function() return case() and #variables() or 0 end, spill = true,
    cell = function(k, col)
      local v = variables()[k]
      local h = case().set and case().set[v]
      if col.key == "var" then return VARTEXT[v] or v .. " (deg)" end
      if col.key == "by" then
        if type(h) == "table" then return (next(h)) end
        return "value", h == nil and "dim" or nil
      end
      if type(h) == "table" then return g4(select(2, next(h))) end
      return g4(h or 0), h == nil and "dim" or nil
    end,
    value = function(k, col)
      local h = case().set and case().set[variables()[k]]
      if col.key == "by" then return type(h) == "table" and (next(h)) or "value" end
      if type(h) == "table" then return full(select(2, next(h))) end
      return h and full(h)
    end,
    edit = function(k, col, text)
      local v = variables()[k]
      local h = case().set and case().set[v]
      local cur = type(h) == "table" and select(2, next(h)) or h or 0
      if col.key == "by" then
        local by = trim(text):lower()
        if by == "" or by == "value" then
          return case_change(function(cf, n) return config.case_hold(cf, n, v, cur) end)
        end
        return case_change(function(cf, n) return config.case_hold(cf, n, v, by, cur) end)
      end
      local x, why = number(text)
      if not x then return nil, why end
      if type(h) == "table" then
        local con = next(h)
        return case_change(function(cf, n) return config.case_hold(cf, n, v, con, x) end)
      end
      return case_change(function(cf, n) return config.case_hold(cf, n, v, x) end)
    end,
    clear = function(k)
      local v = variables()[k]
      return case_change(function(cf, n) return config.case_hold(cf, n, v, nil) end)
    end,
  }

  local sweep = tui.grid{
    columns = {
      {title = "sweep of", width = 9, key = "of"},
      {title = "start", width = 7, align = "r", key = 1},
      {title = "end", width = 7, align = "r", key = 2},
      {title = "step", width = 7, align = "r", key = 3},
    },
    count = function() return case() and 1 or 0 end, spill = true,
    cell = function(_, col)
      local key, range = next(case().sweep or {})
      if not key then return col.key == "of" and "none" or "", "dim" end
      if col.key == "of" then return key end
      return g4(range[col.key])
    end,
    value = function(_, col)
      local key, range = next(case().sweep or {})
      if not key then return "" end
      if col.key == "of" then return key end
      return full(range[col.key])
    end,
    edit = function(_, col, text)
      local key, range = next(case().sweep or {})
      range = range and {table.unpack(range)} or {0, 10, 1}
      if col.key == "of" then
        key = trim(text)
        if key == "" or key == "none" then
          return case_change(function(cf, n) return config.case_sweep(cf, n, nil) end)
        end
      else
        if not key then return nil, "first say what is swept: alpha, cl, a control ..." end
        local x, why = number(text)
        if not x then return nil, why end
        range[col.key] = x
      end
      return case_change(function(cf, n) return config.case_sweep(cf, n, key, range) end)
    end,
    clear = function()
      return case_change(function(cf, n) return config.case_sweep(cf, n, nil) end)
    end,
  }

  -- --- the checks' screen -------------------------------------------------------------------------
  local checks = tui.list{
    count = function() return #D.checks end,
    item = function(i)
      local c = D.checks[i]
      return c.level .. ": " .. c.text, c.level == "error" and "red" or "yellow"
    end,
  }

  -- --- layout --------------------------------------------------------------------------------------
  list = tui.list{
    count = function() return #E.cfg.surfaces end,
    item = function(i)
      local s = E.cfg.surfaces[i]
      return (shape.main(E.cfg) == s and "*" or " ") .. s.name
    end,
  }

  local LW, RC = 9, 13                  -- the list's width; where the right side starts
  local function bottom(rows) return rows - 5 end   -- the separator row
  local function middle(rows)          -- the panels' and controls' heights
    local avail = bottom(rows) - 7
    local hc = math.max(2, math.min((surf() and surf().controls and #surf().controls or 0) + 1, 4))
    return math.max(2, avail - hc - 1), hc
  end
  local function right(cols) return cols - RC end

  local geom_panes = {
    {widget = list, place = function(rows) return 3, 2, bottom(rows) - 3, LW end},
    {widget = place, place = function(_, cols) return 2, RC, 2, right(cols) end},
    {widget = root, place = function(_, cols) return 4, RC, 2, right(cols) end},
    {widget = panels, place = function(rows, cols) return 7, RC, (middle(rows)), right(cols) end},
    {widget = controls, place = function(rows, cols)
      local hp, hc = middle(rows)
      return 7 + hp + 1, RC, hc, right(cols)
    end},
    {widget = ref, place = function(rows, cols) return bottom(rows) + 2, 2, 1, cols - 2 end},
  }
  local vlm_panes = {
    {widget = list, place = function(rows) return 3, 2, bottom(rows) - 3, LW end},
    {widget = vsurf, place = function(_, cols) return 2, RC, 2, right(cols) end},
    {widget = vpanels, place = function(rows, cols) return 5, RC, bottom(rows) - 5, 40 end},
    {widget = vconf, place = function(rows, cols) return 5, RC + 42, 2, 8 end},
  }
  caselist = tui.list{
    count = function() return E.cfg.cases and #E.cfg.cases or 0 end,
    item = function(i) return " " .. E.cfg.cases[i].name end,
  }
  local case_panes = {
    {widget = caselist, place = function(rows) return 3, 2, bottom(rows) - 3, LW end},
    {widget = cond, place = function(_, cols) return 2, RC, 2, right(cols) end},
    {widget = cg, place = function(_, cols) return 4, RC, 2, right(cols) end},
    {widget = set, place = function(rows) return 7, RC, bottom(rows) - 10, 34 end},
    {widget = sweep, place = function(rows) return bottom(rows) - 2, RC, 2, 34 end},
  }
  local check_panes = {
    {widget = checks, place = function(rows, cols) return 3, 2, rows - 5, cols - 2 end},
  }

  local function mb(bytes) return ("%.1f MB"):format(bytes / 1e6) end

  local function checks_text()
    local ne, nw = 0, 0
    for _, c in ipairs(D.checks) do
      if c.level == "error" then ne = ne + 1 else nw = nw + 1 end
    end
    if ne + nw == 0 then return "checks: ok", "green" end
    local parts = {}
    if ne > 0 then parts[#parts + 1] = ne .. (ne == 1 and " error" or " errors") end
    if nw > 0 then parts[#parts + 1] = nw .. (nw == 1 and " warning" or " warnings") end
    return "checks: " .. table.concat(parts, ", ") .. ": " .. D.checks[1].text, ne > 0 and "red" or "yellow"
  end

  local function title(c, what)
    c:fill(1, 1, c.cols, "reverse")
    local name = E.path and E.path:match("[^/]*$") or E.cfg.name
    c:put(1, 2, name .. "  \u{2500}\u{2500} " .. what, "reverse bold")
    if E.modified then c:put(1, c.cols - 9, "modified", "reverse") end
  end

  local function frame(c)
    c:put(2, 2, "SURFACES", "dim")
    for r = 2, bottom(c.rows) - 1 do c:put(r, RC - 2, "\u{2502}", "dim") end
    c:fill(bottom(c.rows), 1, c.cols, "dim", "\u{2500}")
    c:put(bottom(c.rows), RC - 2, "\u{2534}", "dim")
  end

  local function draw_geom(c)
    title(c, "geom")
    frame(c)
    local s = surf()
    local b = bottom(c.rows)
    if s then
      if s.attach then
        for _, col in ipairs(place_cols) do
          if col.key == "x" or col.key == "y" or col.key == "z" then col.title = "d" .. col.key end
        end
      else
        for _, col in ipairs(place_cols) do
          if col.key == "x" or col.key == "y" or col.key == "z" then col.title = col.key end
        end
      end
      local hp = middle(c.rows)
      if not (s.controls and #s.controls > 0) then
        c:put(7 + hp + 2, RC, "no controls (a adds one)", "dim")
      end
      local f = shape.figures(E.cfg, D.S, s.name)
      if f and f.mac then
        c:put(b + 1, 2, ("%s: span %s  area %s  AR %.2f  taper %.2f  MAC %s at s %s"):format(
          s.name, f3(f.bspan), f3(f.barea), f.ar, f.taper, f3(f.mac), f3(f.ymac)))
      elseif D.S[s.name].err then
        c:put(b + 1, 2, s.name .. ": " .. D.S[s.name].err, "red")
      end
    end
    local v = D.vlm and ("vlm: %d vortices, %s"):format(D.vlm.n, mb(D.vlm.bytes)) or "vlm: -"
    c:put(b + 3, 2, v)
    local ct, ca = checks_text()
    c:put(b + 3, 2 + #v + 4, tui.cut(ct, c.cols - #v - 6), ca)
    local w = app:focused() and app:focused().widget
    local help = w == list and "a add d del  r name  m main" or (w == panels or w == controls) and
      "Enter edit  a add d del" or "Enter edit  Del default"
    c:put(c.rows - 1, 2, help .. "  c check  v vlm  k cases  w web" .. (w == list and "" or "  u undo")
      .. "  s save  q quit", "dim")
  end

  local function draw_vlm(c)
    title(c, "vlm")
    frame(c)
    local s = surf()
    local b = bottom(c.rows)
    c:put(4, RC, "panels", "dim")
    c:put(4, RC + 42, "configuration", "dim")
    if D.vlm then
      c:put(b + 1, 2, ("vlm: %d vortices, %s"):format(D.vlm.n, mb(D.vlm.bytes)))
      if s then
        local v = D.vlm.surfaces[s.name]
        c:put(b + 2, 2, ("%s: %d chordwise \u{d7} %d strips%s = %d vortices"):format(s.name, v.nc,
          v.n // v.nc // (config.mirrored(s) and 2 or 1), config.mirrored(s) and " \u{d7} 2" or "", v.n), "dim")
      end
    else
      c:put(b + 1, 2, "vlm: " .. tostring(D.vlmerr), "red")
    end
    c:put(c.rows - 1, 2, "Enter edit  C-g cancel  Del default  Tab  v geometry  u undo  s save  q quit", "dim")
  end

  local function draw_cases(c)
    title(c, "cases")
    c:put(2, 2, "CASES", "dim")
    for r = 2, bottom(c.rows) - 1 do c:put(r, RC - 2, "\u{2502}", "dim") end
    c:fill(bottom(c.rows), 1, c.cols, "dim", "\u{2500}")
    c:put(bottom(c.rows), RC - 2, "\u{2534}", "dim")
    local b = bottom(c.rows)
    local cs = case()
    if not cs then
      c:put(3, RC, "no run cases (a adds one in the list)", "dim")
    else
      local V, how = shape.speed(cs, D.ref.area)
      local rho, nu = shape.air(cs)
      local line
      if V then
        local m = shape.main(E.cfg)
        local r = m and D.S[m.name]
        local re = ""
        if r and not r.err then
          re = ("  Re %s: root %.0fk, tip %.0fk"):format(m.name, V * r.st[0].c / nu / 1000,
            V * r.st[#r.st].c / nu / 1000)
        end
        line = ("V %.2f m/s%s%s"):format(V, how == "mass" and " (from the mass and CL)" or "", re)
      elseif how == "solved" then
        line = "V from the mass and the solved CL"
      else
        line = "no speed: no profile drag"
      end
      c:put(b + 1, 2, cs.name .. ": " .. line)
      local key, range = next(cs.sweep or {})
      local n = key and #config.sweep_points(range) or 1
      c:put(b + 2, 2, ("%d point%s, rho %.4f, nu %.3e"):format(n, n == 1 and "" or "s", rho, nu), "dim")
      c:put(7, RC + 36, "set by: value, or cl cy", "dim")
      c:put(8, RC + 36, "rm pm ym (moments), or", "dim")
      c:put(9, RC + 36, "a control's deflection", "dim")
    end
    local w = app:focused() and app:focused().widget
    local help = w == caselist and "a add  d del  r rename" or "Enter edit  Del default  Tab next"
    c:put(c.rows - 1, 2, help .. "  k geometry  u undo  s save  q quit", "dim")
  end

  local function draw_checks(c)
    title(c, "checks")
    if #D.checks == 0 then c:put(3, 2, "no complaints", "green") end
    c:put(c.rows - 1, 2, "c back", "dim")
  end

  local function mode(m)
    E.mode = m
    app.opts.panes = m == "vlm" and vlm_panes or m == "checks" and check_panes
      or m == "cases" and case_panes or geom_panes
    app.focus = m == "checks" and 1 or m == "cases" and (case() and 2 or 1) or (m == "vlm" and 3 or 4)
  end

  local function save(a)
    if not E.path then
      local p = a:ask("save as: ", E.cfg.name .. ".json")
      if not p or trim(p) == "" then return end
      E.path = trim(p)
    end
    local n, why = store.save(E.path, E.cfg)
    if not n then a:message("not saved: " .. tostring(why)) return end
    E.modified = false
    a:message(("saved %s: %d bytes"):format(E.path, n))
  end

  -- The 3D page (§12b), of the configuration as it is on the screen, saved or not.
  local function web(a)
    local out, url, notes = require("view").write(E.cfg, D.S, E.path)
    if not out then a:message("no 3D page: " .. tostring(url)) return end
    a:message("3D page: " .. (url and "http://<this board>" .. url or out)
      .. (#notes > 0 and "  (" .. notes[1] .. ")" or ""))
  end

  -- Keys the panes don't use: moving between grids, and the commands.
  local function key(a, k)
    local p = a:focused()
    local w = p and p.widget
    if k == "q" or k == "C-q" then
      if not E.modified or a:confirm("quit without saving?") then a:quit() end
      return
    elseif k == "s" or k == "C-s" then return save(a)
    elseif k == "u" or k == "C-z" then
      local before = table.remove(E.undo)
      if not before then a:message("nothing to undo") return end
      E.cfg = before
      E.modified = true
      derive()
      return
    end
    if E.mode == "checks" then
      if k == "esc" or k == "c" then mode("geom") end
      return
    end
    if k == "v" then return mode(E.mode == "vlm" and "geom" or "vlm") end
    if k == "k" then return mode(E.mode == "cases" and "geom" or "cases") end
    if k == "esc" and (E.mode == "vlm" or E.mode == "cases") then return mode("geom") end
    if k == "c" then return mode("checks") end
    if k == "w" then return web(a) end
    local lists = w == list or w == caselist
    if (k == "up" or k == "down") and not lists then
      local panes, i = a.opts.panes, a.focus
      local j = i + (k == "up" and -1 or 1)
      if panes[j] and panes[j].widget ~= list and panes[j].widget ~= caselist then
        a.focus = j
        local g = panes[j].widget
        g.row = k == "up" and math.max(1, g:count()) or 1
      end
      return
    end
    if k == "right" and lists then a.focus = 2 return end
    if E.mode == "cases" then
      local cs = case()
      if w == caselist and (k == "a" or k == "insert") then
        local name = a:ask("new case: ")
        if not name or trim(name) == "" then return end
        local ok, why = change(function(c) return config.case_add(c, trim(name)) end)
        if not ok then a:message(why) return end
        caselist.sel = #E.cfg.cases
      elseif w == caselist and k == "d" and cs then
        if a:confirm("delete case " .. cs.name .. "?") then
          local ok, why = change(function(c) return config.case_del(c, cs.name) end)
          if not ok then a:message(why) end
          caselist.sel = math.max(1, math.min(caselist.sel, E.cfg.cases and #E.cfg.cases or 1))
        end
      elseif w == caselist and k == "r" and cs then
        local name = a:ask("rename " .. cs.name .. " to: ", cs.name)
        if name then
          local ok, why = change(function(c) return config.case_rename(c, cs.name, trim(name)) end)
          if not ok then a:message(why) end
        end
      elseif k == "a" or k == "d" or k == "r" then
        a:message("a, d and r work on the cases' list: move to it first")
      end
      return
    end
    if E.mode ~= "geom" then return end
    local s = surf()
    if k == "m" and s then
      local m = E.cfg.main == s.name and nil or s.name
      change(function(c) return config.set_main(c, m) end)
    elseif w == list and (k == "a" or k == "insert") then
      local name = a:ask("new surface: ")
      if not name or trim(name) == "" then return end
      name = trim(name)
      local ok, why = change(function(c)
        local new, e = config.surface_add(c, name)
        if not new then return nil, e end
        local p0 = config.panel_insert(c, name, 1, {span = 0.2, chord = 0.2})
        return p0 and config.set_root(c, name, "chord", 0.2)
      end)
      if not ok then a:message(why) return end
      list.sel = #E.cfg.surfaces
    elseif w == list and k == "d" and s then
      if a:confirm("delete surface " .. s.name .. "?") then
        local ok, why = change(function(c) return config.surface_del(c, s.name) end)
        if not ok then a:message(why) end
        if #E.cfg.surfaces == 0 then
          change(function(c)
            local new = config.surface_add(c, "wing")
            return new and config.panel_insert(c, "wing", 1, {span = 0.2, chord = 0.2})
              and config.set_root(c, "wing", "chord", 0.2)
          end)
        end
      end
    elseif w == list and k == "r" and s then
      local name = a:ask("rename " .. s.name .. " to: ", s.name)
      if name then
        local ok, why = change(function(c) return config.surface_rename(c, s.name, trim(name)) end)
        if not ok then a:message(why) end
      end
    elseif k == "r" then
      local name = a:ask("configuration name: ", E.cfg.name)
      if name then
        local ok, why = change(function(c) return config.rename(c, trim(name)) end)
        if not ok then a:message(why) end
      end
    elseif w == panels and (k == "a" or k == "insert") and s then
      local k0 = panels.row
      local p = s.panels[k0] or s.panels[#s.panels]
      local ok, why = change(function(c)
        return config.panel_insert(c, s.name, k0 + 1, {span = p.span, sweep = p.sweep,
          dihedral = p.dihedral, chord = p.chord})
      end)
      if not ok then a:message(why) else panels.row = k0 + 1 end
    elseif w == panels and k == "d" and s then
      local ok, why = change(function(c) return config.panel_del(c, s.name, panels.row) end)
      if not ok then a:message(why) end
    elseif w == controls and (k == "a" or k == "insert") and s then
      local name = a:ask("control name: ")
      if not name or trim(name) == "" then return end
      local ok, why = change(function(c)
        return config.control_add(c, s.name, {name = trim(name), eta = {0, 1}, cf = {0.25}})
      end)
      if not ok then a:message(why) else controls.row = #s.controls end
    elseif w == controls and k == "d" and s and s.controls then
      local ok, why = change(function(c) return config.control_del(c, s.name, controls.row) end)
      if not ok then a:message(why) end
    elseif (k == "a" or k == "d") then
      a:message(k == "a" and "a adds a surface, panel or control: move to that list first"
        or "d deletes the surface, panel or control under the cursor")
    end
  end

  app = tui.app{
    panes = geom_panes,
    draw = function(_, c)
      if E.mode == "vlm" then draw_vlm(c) elseif E.mode == "checks" then draw_checks(c)
      elseif E.mode == "cases" then draw_cases(c) else draw_geom(c) end
    end,
    key = key,
  }
  app.focus = 4
  derive()
  app:run(scr)
  return E
end
