-- hostlfs.lua: as much of LuaFileSystem as fs.lua uses, by the shell, for a workstation without it.
-- Not installed on a board.
local io, os = io, os
local M = {}

local function q(path) return "'" .. path:gsub("'", "'\\''") .. "'" end

local function ask(cmd)
  local p = assert(io.popen(cmd))
  local s = p:read("a")
  p:close()
  return s
end

function M.attributes(path, name)
  -- GNU's stat, else BSD's
  local kind, time, size = ask("export LC_ALL=C; stat -L -c '%F|%Y|%s' -- " .. q(path) .. " 2>/dev/null || stat -L -f '%HT|%m|%z' -- "
    .. q(path) .. " 2>/dev/null"):lower():match("^(.-)|(%d+)|(%d+)")
  if not kind then return nil, "cannot obtain information from file '" .. path .. "'", 2 end
  local t = { mode = kind:find("^regular") and "file" or kind, modification = math.tointeger(tonumber(time)),
              size = math.tointeger(tonumber(size)) }
  if name then return t[name] end
  return t
end

function M.dir(path)
  return ask("ls -1a -- " .. q(path) .. " 2>/dev/null"):gmatch("[^\n]+")
end

local function run(cmd, path)
  if os.execute(cmd .. " -- " .. q(path) .. " 2>/dev/null") then return true end
  return nil, "can't " .. cmd .. " " .. path
end
function M.mkdir(path) return run("mkdir", path) end
function M.rmdir(path) return run("rmdir", path) end

return M
