-- A configuration's file (geom/DESIGN.md §12): JSON, one configuration a file. JSON is sos.json on the
-- board, hostjson.lua on a workstation.
local config = require("config")
local M = {}

local files = require("fs")
local json = rawget(_G, "sos") and sos.json or require("hostjson")

M.json = json

function M.load(path)
  local text, err = files.read(path)
  if not text then return nil, path .. ": " .. tostring(err) end
  local t, jerr = json.decode(text)
  if type(t) ~= "table" then return nil, path .. ": " .. tostring(jerr or "not a configuration") end
  local cfg, cerr = config.adopt(t)
  if not cfg then return nil, path .. ": " .. cerr end
  return cfg
end

function M.save(path, cfg)
  local ok, text = pcall(json.encode, cfg)
  if not ok then return nil, tostring(text) end
  local done, err = files.write(path, text .. "\n")
  if not done then return nil, path .. ": " .. tostring(err) end
  return #text + 1
end

return M
