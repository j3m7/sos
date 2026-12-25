-- SPDX-License-Identifier: GPL-3.0-or-later
-- Copyright (C) 2026 Julio Martinez
--
-- tools/board/torture.py's core 1 lane: follow.lua <in> <out> <last line>. Reads a file that
-- another session is appending to, until its last line has come, and writes to <out> the SHA-256
-- and the length of all it read.

local path, out, last = arg[1], arg[2], arg[3] .. "\n"
local at, got, till = 0, {}, sos.uptime() + 150
local why = "no last line"

local function write(s)
  local f = assert(io.open(out, "w"))
  f:write(s)
  assert(f:close())
end

-- Closed again after each piece: nobody can append to a file that is open here.
local function read_on()
  local f, err = io.open(path)
  if not f then return nil, err end
  f:seek("set", at)
  local s
  s, err = f:read(4096)
  f:close()
  return s, err
end

while sos.uptime() < till do
  local s, err = read_on()
  if s then
    at = at + #s
    got = { table.concat(got) .. s }
    if got[1]:sub(-#last) == last then
      write(sos.hash("sha256", got[1]) .. " " .. at .. "\n")
      return
    end
  else
    why = err or why
    sos.sleep(100)
  end
end
write("gave up after " .. at .. " bytes: " .. why .. "\n")
