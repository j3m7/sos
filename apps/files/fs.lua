-- fs.lua: files and directories for the apps, over Lua's io and os and LuaFileSystem's lfs, on the
-- board as on a workstation (one without LuaFileSystem has hostlfs.lua in its place). A failure is nil
-- and why, without the path; a write that didn't fit on the card is one.

local board = rawget(_G, "sos") ~= nil
local there, lfs = pcall(require, "lfs")
if not there then
  if board then error("this program needs a newer SOS (one with lfs): update the image", 0) end
  lfs = require("hostlfs")
end

local M = {}

M.clock = board and sos.uptime or os.clock

-- Why something failed, without the path that io (and on SOS a file too) puts before it: the callers
-- say it themselves.
local function bare(path, why)
  why = tostring(why)
  if why:sub(1, #path + 2) == path .. ": " then return why:sub(#path + 3) end
  return why
end

local function open(path, mode)
  local f, why = io.open(path, mode)
  if f then return f end
  return nil, bare(path, why)
end

-- The whole file, or up to n bytes from an offset ("" past its end).
function M.read(path, offset, n)
  local f, why = open(path, "rb")
  if not f then return nil, why end
  local s, bad
  if offset and offset > 0 then s, bad = f:seek("set", offset) end
  if not bad then
    s, bad = f:read(n or "a")
    s = s or not bad and "" or nil
  end
  f:close()
  if not s then return nil, bare(path, bad) end
  return s
end

-- What a write leaves in its buffer is written by close: both can fail.
local function put(mode)
  return function(path, s)
    local f, why = open(path, mode)
    if not f then return nil, why end
    local wrote, bad = f:write(s)
    local closed, worse = f:close()
    if wrote and closed then return true end
    return nil, bare(path, bad or worse)
  end
end
M.write, M.append = put("wb"), put("ab")

-- Written beside the old file, then put in its place: nobody gets half of it.
function M.replace(path, s)
  local tmp = path .. ".tmp"
  local ok, why = M.write(tmp, s)
  if ok then ok, why = os.rename(tmp, path) end
  if ok then return true end
  os.remove(tmp)
  return nil, bare(tmp, why)
end

function M.exists(path) return lfs.attributes(path, "mode") ~= nil end
function M.is_dir(path) return lfs.attributes(path, "mode") == "directory" end
function M.size(path) return lfs.attributes(path, "size") end
function M.time(path) return lfs.attributes(path, "modification") end

-- The directory, and those above it that aren't there.
function M.mkdir(path)
  if M.is_dir(path) then return true end
  local up = path:match("^(.+)/[^/]+/*$")
  if up then
    local ok, why = M.mkdir(up)
    if not ok then return nil, why end
  end
  return lfs.mkdir(path)
end

-- The names in a directory, sorted; nil and why if it is none. With `pick`, what that gives for each name.
function M.names(path, pick)
  if not M.is_dir(path) then return nil, "no such directory" end
  local out = {}
  for name in lfs.dir(path) do
    if name ~= "." and name ~= ".." then out[#out + 1] = not pick and name or pick and pick(name) or nil end
  end
  table.sort(out)
  return out
end

-- A directory of files, with them.
function M.remove_dir(path)
  local names = M.names(path)
  if not names then return true end
  for _, name in ipairs(names) do
    local ok, why = os.remove(path .. "/" .. name)
    if not ok then return nil, bare(path .. "/" .. name, why) end
  end
  return lfs.rmdir(path)
end

return M
