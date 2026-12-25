-- geom: the full-screen editor of a configuration's geometry (geom/DESIGN.md).
--   lua geom.lua [<file.json>]
-- A file that doesn't exist yet is made when saved. On SOS install.sh puts it in ~/apps,
-- started as `geom`; it needs its state in PSRAM (`lua -p`). This file's directory, ../tui and
-- ../airfoils are searched first, then ../foil, whose sections and splines the 3D view uses.
local board = rawget(_G, "sos") ~= nil
if board and not sos.screen then
  print("geom: this SOS has no sos.screen (it came in f7b10309); update the image")
  return
end
do
  local dir = arg and arg[0] and arg[0]:match("^(.*)/[^/]*$") or "."
  package.path = dir .. "/?.lua;" .. dir .. "/../tui/?.lua;" .. dir .. "/../airfoils/?.lua;"
    .. dir .. "/../foil/?.lua;" .. dir .. "/../files/?.lua;" .. package.path
end
local tui = require("tui")
local config = require("config")
local store = require("store")
local exists = require("fs").exists

-- Whether the airfoil database has a name; nil when the database module isn't installed.
local known
do
  local ok, airfoil = pcall(require, "airfoil")
  if ok then
    local seen = {}
    function known(name)
      if seen[name] == nil then seen[name] = airfoil.builtin(name) or exists(airfoil.path(name)) end
      return seen[name]
    end
  end
end

-- A new configuration: one surface to start from, named after the file.
local function fresh(path)
  local name = path and path:match("([^/]*)$"):gsub("%.json$", ""):gsub("[^%w_%-]", "_") or "untitled"
  local cfg = config.new(name:sub(1, 24)) or config.new("untitled")
  config.surface_add(cfg, "wing")
  config.set_root(cfg, "wing", "chord", 0.25)
  config.panel_insert(cfg, "wing", 1, {span = 0.5, chord = 0.15})
  return cfg
end

local path = arg and arg[1]
local cfg
if path and exists(path) then
  local why
  cfg, why = store.load(path)
  if not cfg then print("geom: " .. why) return end
else
  cfg = fresh(path)
end

local ok, why = tui.run(function(scr) require("editor")(scr, cfg, path, known) end)
if ok == nil and why then print("geom: " .. why) end
